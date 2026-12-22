#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Download Amazon Seller Central Payment Settlement Reports (.txt Flat File V2)
and Payment Statement PDFs (.pdf) across all NA, EU/UK, and JP marketplaces
and ALL Account Types (Standard Orders + Invoiced Orders) via the user's
already-running Google Chrome using the persistent single-Allow CDP daemon
(`/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py`).

Output layout:
  /home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/amazon-payments/<YYYY>/
    payment_<domain>_<YYYY_MM_DD>__to__<YYYY_MM_DD>.txt
    payment_<domain>_<YYYY_MM_DD>__to__<YYYY_MM_DD>[__balance-begin-<amt><CUR>__balance-end-<amt><CUR>]__expenses-<amt><CUR>[__refunded-expenses-<amt><CUR>]__<paid><CUR>.pdf

Critical Seller Central rules (verified live 2026-12-22):
  1. Stay on the regional Seller Central host when switching marketplaces:
       - NA (`https://sellercentral.amazon.com`): United States (`com`), Canada (`ca`), Mexico (`mx`)
       - EU (`https://sellercentral.amazon.co.uk`): United Kingdom (`co.uk`), Germany (`de`),
         France (`fr`), Italy (`it`), Spain (`es`), Netherlands (`nl`), Belgium (`be`),
         Ireland (`ie`), Sweden (`se`), Poland (`pl`), Türkiye (`tr`)
       - JP (`https://sellercentral.amazon.co.jp`): Japan (`jp`)
     Switching across regions from the wrong host redirects to `/ap/signin`.
  2. Always iterate ALL options in `kat-dropdown[name="accountType"]` (`PAYABLE` =
     Standard Orders, `INVOICING` = Invoiced Orders, etc.) and click `Search`
     (`kat-button.search-button`) on `/payments/past-settlements`.
  3. Generate the PDF via Chrome CDP `Page.printToPDF` on `/payments/dashboard/index.html`
     after selecting the matching `Account Type` and `Settlement Period` and verifying
     `.print-margin` matches the expected period & amounts.
  4. Never calls `browser.close()`, never closes existing user tabs, and aborts
     immediately (exit code 42) on `/ap/signin`, OTP/2FA, or CAPTCHA challenges.

Usage:
  download_amazon_payments.py scan     [--domains com,fr,...] [--since YYYY-MM-DD]
  download_amazon_payments.py download [--domains com,fr,...] [--since YYYY-MM-DD] [--force]
  download_amazon_payments.py audit    [--output-dir PATH] [--since YYYY-MM-DD]
"""

from __future__ import annotations

import argparse
import base64
import datetime as dt
import json
import os
import re
import shutil
import sys
import tempfile
from dataclasses import dataclass
from decimal import Decimal, InvalidOperation, ROUND_HALF_UP
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

CREATE_PAGE_DIR = Path("/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page")
if str(CREATE_PAGE_DIR) not in sys.path:
    sys.path.insert(0, str(CREATE_PAGE_DIR))

from chrome_daemon import send_cmd  # noqa: E402

DEFAULT_OUTPUT_DIR = Path("/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/amazon-payments")
CHECK_SCRIPT_PATH = Path("/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/check_amz_payments.py")


@dataclass(frozen=True)
class MarketplaceConfig:
    domain: str
    region: str
    host: str
    switcher_name: str
    currency: str
    date_order: str  # "MDY", "DMY", "YMD"
    decimals: int = 2


MARKETPLACES: Dict[str, MarketplaceConfig] = {
    # North America
    "com":   MarketplaceConfig("com",   "na", "https://sellercentral.amazon.com",   "United States",  "USD", "MDY", 2),
    "ca":    MarketplaceConfig("ca",    "na", "https://sellercentral.amazon.com",   "Canada",         "CAD", "YMD", 2),
    "mx":    MarketplaceConfig("mx",    "na", "https://sellercentral.amazon.com",   "Mexico",         "MXN", "MDY", 2),
    # Europe & UK
    "co.uk": MarketplaceConfig("co.uk", "eu", "https://sellercentral.amazon.co.uk", "United Kingdom", "GBP", "DMY", 2),
    "de":    MarketplaceConfig("de",    "eu", "https://sellercentral.amazon.co.uk", "Germany",        "EUR", "DMY", 2),
    "fr":    MarketplaceConfig("fr",    "eu", "https://sellercentral.amazon.co.uk", "France",         "EUR", "DMY", 2),
    "it":    MarketplaceConfig("it",    "eu", "https://sellercentral.amazon.co.uk", "Italy",          "EUR", "DMY", 2),
    "es":    MarketplaceConfig("es",    "eu", "https://sellercentral.amazon.co.uk", "Spain",          "EUR", "DMY", 2),
    "nl":    MarketplaceConfig("nl",    "eu", "https://sellercentral.amazon.co.uk", "Netherlands",    "EUR", "DMY", 2),
    "be":    MarketplaceConfig("be",    "eu", "https://sellercentral.amazon.co.uk", "Belgium",        "EUR", "DMY", 2),
    "ie":    MarketplaceConfig("ie",    "eu", "https://sellercentral.amazon.co.uk", "Ireland",        "EUR", "DMY", 2),
    "se":    MarketplaceConfig("se",    "eu", "https://sellercentral.amazon.co.uk", "Sweden",         "SEK", "DMY", 2),
    "pl":    MarketplaceConfig("pl",    "eu", "https://sellercentral.amazon.co.uk", "Poland",         "PLN", "DMY", 2),
    "tr":    MarketplaceConfig("tr",    "eu", "https://sellercentral.amazon.co.uk", "Türkiye",        "TRY", "DMY", 2),
    # Japan
    "jp":    MarketplaceConfig("jp",    "jp", "https://sellercentral.amazon.co.jp", "Japan",          "JPY", "MDY", 0),
}

DEFAULT_DOMAIN_ORDER: List[str] = [
    "com", "ca", "mx",
    "co.uk", "de", "fr", "it", "es", "nl", "be", "ie", "se", "pl", "tr",
    "jp",
]

PDF_NAME_RE = re.compile(
    r"^payment_(?P<domain>[a-z.]+)_(?P<d1>\d{4}_\d{2}_\d{2})__to__(?P<d2>\d{4}_\d{2}_\d{2})__"
    r"(?:balance-begin-(?P<b1>\d+(?:\.\d{2})?)(?P<b1c>[A-Z]{3})__"
    r"balance-end-(?P<b2>\d+(?:\.\d{2})?)(?P<b2c>[A-Z]{3})__)?"
    r"expenses-(?P<exp>\d+(?:\.\d{2})?)(?P<expc>[A-Z]{3})"
    r"(?:__refunded-expenses-(?P<ref>\d+(?:\.\d{2})?)(?P<refc>[A-Z]{3}))?"
    r"__(?P<paid>-?\d+(?:\.\d{2})?)(?P<paidc>[A-Z]{3})\.pdf$"
)

TXT_NAME_RE = re.compile(
    r"^payment_(?P<domain>[a-z.]+)_(?P<d1>\d{4}_\d{2}_\d{2})__to__(?P<d2>\d{4}_\d{2}_\d{2})\.txt$"
)


class AuthOrCaptchaBlockedError(RuntimeError):
    """Raised immediately (exit code 42) on Seller Central signin / 2FA / CAPTCHA."""


def daemon_exec(code: str, timeout: float = 170.0) -> Any:
    resp = send_cmd({"action": "exec", "code": code}, timeout=timeout)
    if not resp.get("ok"):
        err = resp.get("traceback") or resp.get("error") or "Daemon exec failed"
        if "AUTH_OR_CAPTCHA_BLOCKED:" in err:
            raise AuthOrCaptchaBlockedError(err)
        raise RuntimeError(err)
    return resp.get("result")


# ─── Date & Money Parsing Helpers ────────────────────────────────────────────

def parse_iso_date(s: str) -> dt.date:
    return dt.date.fromisoformat(s.strip())


def parse_ymd_underscore(s: str) -> dt.date:
    return dt.datetime.strptime(s, "%Y_%m_%d").date()


def fmt_ymd_underscore(d: dt.date) -> str:
    return d.strftime("%Y_%m_%d")


def parse_ui_date(token: str, date_order: str) -> dt.date:
    """Parse a Seller Central UI date string given marketplace date order."""
    s = token.strip()
    # ISO YYYY-MM-DD (Canada)
    m = re.fullmatch(r"(\d{4})-(\d{1,2})-(\d{1,2})", s)
    if m:
        return dt.date(int(m.group(1)), int(m.group(2)), int(m.group(3)))
    # YYYY/MM/DD
    m = re.fullmatch(r"(\d{4})/(\d{1,2})/(\d{1,2})", s)
    if m:
        return dt.date(int(m.group(1)), int(m.group(2)), int(m.group(3)))
    # Slash-separated M/D/YYYY or D/M/YYYY
    m = re.fullmatch(r"(\d{1,2})/(\d{1,2})/(\d{4})", s)
    if m:
        a, b, y = int(m.group(1)), int(m.group(2)), int(m.group(3))
        if date_order == "MDY":
            return dt.date(y, a, b)
        if date_order == "DMY":
            return dt.date(y, b, a)
        # Fallback heuristic
        return dt.date(y, a, b) if a <= 12 and b > 12 else dt.date(y, b, a)
    # Dot-separated DD.MM.YYYY
    m = re.fullmatch(r"(\d{1,2})\.(\d{1,2})\.(\d{4})", s)
    if m:
        return dt.date(int(m.group(3)), int(m.group(2)), int(m.group(1)))
    raise ValueError(f"Unrecognized UI date token {token!r} (order={date_order})")


def parse_period_range(period_text: str, date_order: str) -> Optional[Tuple[dt.date, dt.date]]:
    """Parse '11/25/2026 – 12/9/2026' or '2026-11-25 – 2026-12-09'. Returns None if open ('Present')."""
    txt = period_text.strip()
    if "present" in txt.lower() or "open" in txt.lower():
        return None
    parts = re.split(r"\s*[–—-]\s+", txt)
    if len(parts) != 2:
        # Handle ISO dates with single hyphen separator: '2026-11-25 - 2026-12-09'
        m = re.match(r"^(\d{4}-\d{2}-\d{2}|\d{1,2}/\d{1,2}/\d{4})\s*[–—-]\s*(\d{4}-\d{2}-\d{2}|\d{1,2}/\d{1,2}/\d{4})$", txt)
        if not m:
            return None
        parts = [m.group(1), m.group(2)]
    return parse_ui_date(parts[0], date_order), parse_ui_date(parts[1], date_order)


def parse_money(raw: str) -> Decimal:
    """
    Parse localized Amazon money strings into exact Decimal:
      '$3,836.06', '-$332.71', 'MX$791.61', '-MX$383.15', '€1,823.43', '-€134.83',
      '£71.49', '1 833,20 kr', '−790,50 kr', '2124,53 zł', '-319,20 zł',
      '-TRY 35.47', '¥1,599', '-¥506'
    """
    s = raw.strip()
    if not s:
        return Decimal("0")
    # Normalize Unicode minus (U+2212) and narrow/non-breaking spaces
    s = s.replace("\u2212", "-").replace("\u2013", "-")
    neg = "-" in s
    # Keep digits, dots, commas
    num = re.sub(r"[^0-9.,]", "", s)
    if not num:
        return Decimal("0")
    # Determine decimal separator:
    # - Both ',' and '.': whichever appears last is the decimal separator
    # - Only ',': if exactly 2 digits follow last ',', it's decimal (EU); else thousands
    # - Only '.': decimal (or thousands if 3 digits? Amazon never uses '.' for thousands without ',')
    if "," in num and "." in num:
        if num.rfind(",") > num.rfind("."):
            num = num.replace(".", "").replace(",", ".")
        else:
            num = num.replace(",", "")
    elif "," in num:
        after = num.rsplit(",", 1)[1]
        if len(after) in (1, 2):
            num = num.replace(",", ".")
        else:
            num = num.replace(",", "")
    try:
        val = Decimal(num)
    except InvalidOperation as ex:
        raise ValueError(f"Cannot parse money string {raw!r} -> {num!r}") from ex
    return -val if (neg and val != 0) else val


def fmt_amount(val: Decimal, currency: str, decimals: int = 2, signed: bool = False) -> str:
    """Format Decimal amount for Amazon payment filename."""
    v = val if signed else abs(val)
    if decimals == 0 or currency == "JPY":
        q = v.quantize(Decimal("1"), rounding=ROUND_HALF_UP)
        if q == 0:
            return f"0{currency}"
        return f"{int(q)}{currency}"
    q = v.quantize(Decimal("0.01"), rounding=ROUND_HALF_UP)
    if q == 0:
        return f"0.00{currency}"
    return f"{q:.2f}{currency}"


def parse_txt_metadata(txt_path: Path) -> Dict[str, Any]:
    """Read header + summary line (line 2) of a Flat File V2 settlement .txt report."""
    text = txt_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()
    if len(lines) < 2 or not lines[0].startswith("settlement-id\t"):
        return {"valid": False, "error": "Missing Flat File V2 header or summary row"}
    cols = lines[1].split("\t")
    if len(cols) < 6:
        return {"valid": False, "error": f"Summary row has only {len(cols)} columns"}
    sid, start_s, end_s, dep_s, tot_s, cur = [c.strip() for c in cols[:6]]

    def _parse_utc_date(ts: str) -> Optional[dt.date]:
        m = re.match(r"^(\d{4})[-/](\d{2})[-/](\d{2})\b", ts)
        if m:
            return dt.date(int(m.group(1)), int(m.group(2)), int(m.group(3)))
        m = re.match(r"^(\d{2})\.(\d{2})\.(\d{4})\b", ts)
        if m:
            return dt.date(int(m.group(3)), int(m.group(2)), int(m.group(1)))
        return None

    return {
        "valid": True,
        "settlement_id": sid,
        "start_utc_raw": start_s,
        "end_utc_raw": end_s,
        "start_utc_date": _parse_utc_date(start_s),
        "end_utc_date": _parse_utc_date(end_s),
        "deposit_date_raw": dep_s,
        "total_amount": parse_money(tot_s) if tot_s else Decimal("0"),
        "currency": cur,
        "line_count": len(lines),
    }


# ─── Local Inventory Indexing & Timezone-Aware Matching ──────────────────────

@dataclass
class LocalPeriod:
    domain: str
    fn_start: dt.date
    fn_end: dt.date
    pdf_path: Optional[Path] = None
    pdf_meta: Optional[Dict[str, Any]] = None
    txt_path: Optional[Path] = None
    txt_meta: Optional[Dict[str, Any]] = None


def index_local_reports(output_dir: Path) -> Dict[str, List[LocalPeriod]]:
    """Scan output_dir recursively and group existing .pdf and .txt files by (domain, fn_start, fn_end)."""
    by_key: Dict[Tuple[str, dt.date, dt.date], LocalPeriod] = {}
    if not output_dir.exists():
        return {}

    for path in sorted(output_dir.rglob("payment_*")):
        if not path.is_file():
            continue
        name = path.name
        m_pdf = PDF_NAME_RE.match(name)
        if m_pdf:
            dom = m_pdf.group("domain")
            d1 = parse_ymd_underscore(m_pdf.group("d1"))
            d2 = parse_ymd_underscore(m_pdf.group("d2"))
            rec = by_key.setdefault((dom, d1, d2), LocalPeriod(dom, d1, d2))
            rec.pdf_path = path
            rec.pdf_meta = {
                "balance_begin": Decimal(m_pdf.group("b1")) if m_pdf.group("b1") is not None else None,
                "balance_end": Decimal(m_pdf.group("b2")) if m_pdf.group("b2") is not None else None,
                "expenses": Decimal(m_pdf.group("exp")),
                "refunded_expenses": Decimal(m_pdf.group("ref")) if m_pdf.group("ref") is not None else None,
                "paid": Decimal(m_pdf.group("paid")),
                "currency": m_pdf.group("expc"),
                "paid_currency": m_pdf.group("paidc"),
            }
            continue
        m_txt = TXT_NAME_RE.match(name)
        if m_txt:
            dom = m_txt.group("domain")
            d1 = parse_ymd_underscore(m_txt.group("d1"))
            d2 = parse_ymd_underscore(m_txt.group("d2"))
            rec = by_key.setdefault((dom, d1, d2), LocalPeriod(dom, d1, d2))
            rec.txt_path = path
            rec.txt_meta = parse_txt_metadata(path)

    by_domain: Dict[str, List[LocalPeriod]] = {}
    for rec in by_key.values():
        by_domain.setdefault(rec.domain, []).append(rec)
    for dom in by_domain:
        by_domain[dom].sort(key=lambda r: (r.fn_start, r.fn_end))
    return by_domain


def match_local_period(
    local_list: List[LocalPeriod],
    ui_start: dt.date,
    ui_end: dt.date,
    ui_expenses_abs: Optional[Decimal] = None,
) -> Optional[LocalPeriod]:
    """
    Match a Seller Central settlement period to an existing local record using ±1 day
    tolerance (handles historical UTC+7 vs Europe/Paris 1-day shifts on late-UTC periods).
    """
    candidates: List[Tuple[int, LocalPeriod]] = []
    for rec in local_list:
        ds = abs((rec.fn_start - ui_start).days)
        de = abs((rec.fn_end - ui_end).days)
        if ds <= 1 and de <= 1:
            # Prefer exact date match, then expenses match
            score = ds + de
            if ui_expenses_abs is not None and rec.pdf_meta is not None:
                if abs(rec.pdf_meta["expenses"] - ui_expenses_abs) > Decimal("0.02"):
                    score += 10
            candidates.append((score, rec))
    if not candidates:
        return None
    candidates.sort(key=lambda x: x[0])
    return candidates[0][1]


def adjust_dates_for_continuity(
    local_list: List[LocalPeriod],
    ui_start: dt.date,
    ui_end: dt.date,
    account_type: str,
    matched_existing: Optional[LocalPeriod],
) -> Tuple[dt.date, dt.date, Optional[str]]:
    """
    Determine canonical filename (start_date, end_date):
      - If overwriting an existing local period, preserve its existing (fn_start, fn_end)
        so we never create duplicate 1-day-shifted files.
      - If adding a brand-new period right after an existing period whose filename end date
        was shifted +1 day by a historical UTC+7 download (prev.fn_end == ui_start + 1 day
        AND prev.txt_meta.end_utc_date == ui_start), clamp fn_start = prev.fn_end so
        check_amz_payments.py sees a seamless transition with 0 overlap.
    """
    if matched_existing is not None:
        return matched_existing.fn_start, matched_existing.fn_end, "preserved_existing_dates"

    # Look for an immediately preceding local period on the same stream ending at ui_start + 1 day
    for rec in local_list:
        if rec.fn_end == ui_start + dt.timedelta(days=1):
            # Confirm via UTC timestamp if available, or by duration compatibility on com
            utc_matches = (
                rec.txt_meta is not None
                and rec.txt_meta.get("valid")
                and rec.txt_meta.get("end_utc_date") == ui_start
            )
            if utc_matches:
                # On .com, ensure Standard (14d) doesn't clamp against Invoiced (28d+) or vice versa
                rec_days = (rec.fn_end - rec.fn_start).days
                cur_days = (ui_end - ui_start).days
                if account_type == "INVOICING" and rec_days <= 16:
                    continue
                if account_type == "PAYABLE" and rec_days >= 25 and cur_days <= 16:
                    continue
                return rec.fn_end, ui_end, f"clamped_start_for_tz_continuity({ui_start}->{rec.fn_end})"

    return ui_start, ui_end, None


def check_txt_integrity(rec: LocalPeriod, ui_start: dt.date, ui_end: dt.date, ui_payout: Decimal) -> Optional[str]:
    """Return an error reason string if an existing local .txt appears corrupted or mismatched."""
    if rec.txt_path is None:
        return "missing_txt"
    meta = rec.txt_meta
    if not meta or not meta.get("valid"):
        return f"invalid_txt:{meta.get('error') if meta else 'unreadable'}"
    u_s = meta.get("start_utc_date")
    u_e = meta.get("end_utc_date")
    if u_s and abs((u_s - ui_start).days) > 2:
        return f"txt_start_mismatch(txt={u_s},ui={ui_start})"
    if u_e and abs((u_e - ui_end).days) > 2:
        return f"txt_end_mismatch(txt={u_e},ui={ui_end})"
    # Payout check: note negative carry-over or currency conversion may differ slightly,
    # but on identical-period corruption (duplicate of another period), total differs wildly.
    tot = meta.get("total_amount", Decimal("0"))
    if ui_payout >= 0 and abs(tot - ui_payout) > Decimal("0.05"):
        return f"txt_total_mismatch(txt={tot},ui={ui_payout})"
    return None


def parse_begin_cell(begin_text: str) -> Dict[str, Any]:
    """
    Parse the 'Beginning Balance' cell from All Statements table:
      - '$0.00'
      - '-$3.33'
      - '€122.28'
      - 'Amount Carried Forward : -$332.71 Paid to Amazon : $332.71'
    """
    txt = begin_text.strip()
    m_cf = re.search(r"Amount Carried Forward\s*:\s*([^\n]+?)(?:\s+Paid to Amazon|$)", txt, re.I)
    m_paid = re.search(r"Paid to Amazon\s*:\s*([^\n]+)$", txt, re.I)
    if m_cf or m_paid:
        cf = parse_money(m_cf.group(1)) if m_cf else Decimal("0")
        paid_amz = parse_money(m_paid.group(1)) if m_paid else Decimal("0")
        return {
            "has_paid_to_amazon": m_paid is not None and paid_amz != 0,
            "carried_forward": cf,
            "paid_to_amazon": paid_amz,
            "effective_begin": cf + paid_amz,
        }
    val = parse_money(txt)
    return {
        "has_paid_to_amazon": False,
        "carried_forward": None,
        "paid_to_amazon": None,
        "effective_begin": val,
    }


def parse_print_margin_rows(rows: List[Dict[str, str]]) -> Dict[str, Any]:
    """
    Parse structured `.print-margin` breakdown rows from Statement View.
    Returns exact Decimal fields for filename generation.
    """
    info: Dict[str, Any] = {
        "account_type": "",
        "period": "",
        "beginning_balance": Decimal("0"),
        "carried_forward": None,
        "paid_to_amazon": None,
        "sales": Decimal("0"),
        "refunds": Decimal("0"),
        "refunded_expenses": Decimal("0"),
        "expenses": Decimal("0"),
        "account_level_reserve": Decimal("0"),
        "net_proceeds": Decimal("0"),
        "final_disbursement_text": "",
        "footer_text": "",
    }

    def _extract_tail_amount(text: str, label_prefix: str) -> Optional[Decimal]:
        rest = text[len(label_prefix):].strip()
        if not rest:
            return None
        return parse_money(rest)

    for item in rows:
        cls = item.get("cls", "")
        txt = item.get("text", "").strip()
        low = txt.lower()

        if "print-primary-breakdown" in cls:
            if low.startswith("beginning balance"):
                val = _extract_tail_amount(txt, "beginning balance")
                if val is not None:
                    info["beginning_balance"] = val
            elif low.startswith("amount carried forward"):
                val = _extract_tail_amount(txt, "amount carried forward")
                if val is not None:
                    info["carried_forward"] = val
            elif low.startswith("paid to amazon"):
                val = _extract_tail_amount(txt, "paid to amazon")
                if val is not None:
                    info["paid_to_amazon"] = val
            elif low.startswith("sales"):
                val = _extract_tail_amount(txt, "sales")
                if val is not None:
                    info["sales"] = val
            elif low.startswith("refunds"):
                val = _extract_tail_amount(txt, "refunds")
                if val is not None:
                    info["refunds"] = val
            elif low.startswith("expenses"):
                val = _extract_tail_amount(txt, "expenses")
                if val is not None:
                    info["expenses"] = val
            elif low.startswith("account level reserve"):
                val = _extract_tail_amount(txt, "account level reserve")
                if val is not None:
                    info["account_level_reserve"] = val
            elif low.startswith("net proceeds"):
                val = _extract_tail_amount(txt, "net proceeds")
                if val is not None:
                    info["net_proceeds"] = val
        elif "print-secondary-breakdown" in cls:
            if low.startswith("refunded expenses"):
                val = _extract_tail_amount(txt, "refunded expenses")
                if val is not None:
                    info["refunded_expenses"] = val
        elif "group-messages" in cls:
            info["footer_text"] = txt
            m_fd = re.search(r"Final disbursement amount:\s*([A-Z]{3}\s*[0-9., ]+)", txt)
            if m_fd:
                info["final_disbursement_text"] = m_fd.group(1).strip()

    # Effective beginning balance: if Amount Carried Forward + Paid to Amazon exist,
    # sum them (normally cancels to 0 when the previous negative balance was charged).
    if info["carried_forward"] is not None or info["paid_to_amazon"] is not None:
        cf = info["carried_forward"] or Decimal("0")
        pa = info["paid_to_amazon"] or Decimal("0")
        info["effective_beginning_balance"] = cf + pa
    else:
        info["effective_beginning_balance"] = info["beginning_balance"]

    return info


def build_pdf_filename(
    cfg: MarketplaceConfig,
    fn_start: dt.date,
    fn_end: dt.date,
    stmt: Dict[str, Any],
    next_row_begin: Optional[Dict[str, Any]],
) -> Tuple[str, Dict[str, Any]]:
    """
    Build the exact bookkeeping PDF filename compliant with both check_amz_payments.py
    and AmzBooks's PurchaseAmzPaymentsManager::decode().
    """
    cur = cfg.currency
    dec = cfg.decimals

    bal_begin = abs(stmt["effective_beginning_balance"])
    bal_end = abs(stmt["account_level_reserve"])
    expenses = abs(stmt["expenses"])
    ref_exp = abs(stmt["refunded_expenses"])
    net = stmt["net_proceeds"]

    # Rollover rule: if Net Proceeds < 0 and the immediately following settlement period
    # starts with negative Beginning Balance == Net Proceeds WITHOUT Paid to Amazon,
    # Amazon rolled the negative balance into the next period instead of charging the card/bank.
    # In that case the filename's final paid amount MUST be 0 to prevent double-counting.
    rolled_over = False
    paid = net
    if net < 0 and next_row_begin is not None:
        eff_next = next_row_begin["effective_begin"]
        if (
            not next_row_begin["has_paid_to_amazon"]
            and eff_next < 0
            and abs(abs(eff_next) - abs(net)) <= Decimal("0.02")
        ):
            rolled_over = True
            paid = Decimal("0")

    parts = [
        f"payment_{cfg.domain}_{fmt_ymd_underscore(fn_start)}",
        "to",
        fmt_ymd_underscore(fn_end),
    ]
    if bal_begin > 0 or bal_end > 0:
        parts.append(f"balance-begin-{fmt_amount(bal_begin, cur, dec, signed=False)}")
        parts.append(f"balance-end-{fmt_amount(bal_end, cur, dec, signed=False)}")

    parts.append(f"expenses-{fmt_amount(expenses, cur, dec, signed=False)}")
    if ref_exp > 0:
        parts.append(f"refunded-expenses-{fmt_amount(ref_exp, cur, dec, signed=False)}")

    parts.append(fmt_amount(paid, cur, dec, signed=True))
    filename = "__".join(parts) + ".pdf"

    if not PDF_NAME_RE.match(filename):
        raise ValueError(f"Generated filename failed validation regex: {filename}")

    meta = {
        "balance_begin": str(bal_begin),
        "balance_end": str(bal_end),
        "expenses": str(expenses),
        "refunded_expenses": str(ref_exp),
        "net_proceeds": str(net),
        "paid_in_filename": str(paid),
        "rolled_over": rolled_over,
        "currency": cur,
        "final_disbursement": stmt.get("final_disbursement_text") or None,
    }
    return filename, meta


# ─── Shared Chrome CDP Daemon Helpers ────────────────────────────────────────

_DAEMON_HELPERS = r"""
import base64 as _b64
import os as _os
import time as _time

def _get_amz_page():
    page = state.get("amz_pay_page")
    if page is None or page.is_closed():
        page = ctx.new_page()
        state["amz_pay_page"] = page
    page.set_default_timeout(15000)
    page.bring_to_front()
    return page

def _check_auth_or_captcha(page):
    info = page.evaluate('''() => {
        const url = location.href || '';
        const title = document.title || '';
        const body = (document.body ? document.body.innerText : '').slice(0, 1200);
        const isSignin = url.includes('/ap/signin') || url.includes('/ap/mfa') || url.includes('/ap/cvf');
        const hasCaptcha = !!document.querySelector(
            'form[action*="validateCaptcha"], input#captchacharacters, iframe[src*="captcha"], iframe[src*="arkose"]'
        );
        return { url, title, isSignin, hasCaptcha };
    }''')
    if info["isSignin"] or info["hasCaptcha"]:
        raise RuntimeError(
            f"AUTH_OR_CAPTCHA_BLOCKED: Seller Central requires sign-in, 2FA, or CAPTCHA at {info['url']} (title={info['title']!r})."
        )

def _current_country(page):
    return page.evaluate('''() => {
        const el = document.querySelector('#ngstrim-gaps-account-switcher .dropdown-account-switcher-header-label-regional');
        return el ? el.innerText.trim() : null;
    }''')

def _switch_marketplace(page, host, switcher_name):
    # Check if already on this host + marketplace on past-settlements
    if page.url.startswith(host) and "/payments/past-settlements" in page.url:
        cur = _current_country(page)
        if cur == switcher_name:
            return cur
    else:
        page.goto(f"{host}/payments/past-settlements", wait_until="domcontentloaded", timeout=30000)
        page.wait_for_timeout(2200)
        _check_auth_or_captcha(page)
        cur = _current_country(page)
        if cur == switcher_name:
            return cur

    # Use regional full-page account switcher (stays within the same regional host)
    page.goto(f"{host}/account-switcher/default/merchantMarketplace", wait_until="domcontentloaded", timeout=30000)
    page.wait_for_timeout(1800)
    _check_auth_or_captcha(page)
    found = page.evaluate('''(targetName) => {
        const labels = Array.from(document.querySelectorAll('.full-page-account-switcher-account-label'));
        const match = labels.find(el => (el.innerText || '').trim().replace(/\s*\(current\)\s*$/i, '') === targetName);
        if (!match) return { ok: false, avail: labels.map(e => (e.innerText || '').trim()) };
        match.click();
        return { ok: true, text: match.innerText.trim() };
    }''', switcher_name)
    if not found["ok"]:
        raise RuntimeError(f"Marketplace {switcher_name!r} not found on {host}: {found['avail']}")
    page.wait_for_timeout(350)
    page.locator('.full-page-account-switcher-footer kat-button[variant="primary"], .full-page-account-switcher-button kat-button').first.click()
    for _ in range(35):
        page.wait_for_timeout(400)
        if "account-switcher" not in page.url and "ssoResponse" not in page.url:
            break
    page.wait_for_timeout(1000)
    _check_auth_or_captcha(page)
    page.goto(f"{host}/payments/past-settlements", wait_until="domcontentloaded", timeout=30000)
    page.wait_for_timeout(2400)
    _check_auth_or_captcha(page)
    cur = _current_country(page)
    if cur != switcher_name:
        raise RuntimeError(f"Marketplace mismatch after switch on {host}: expected {switcher_name!r}, got {cur!r}")
    return cur

def _select_past_account_type(page, acct_value):
    cur_val = page.evaluate('''() => {
        const dd = document.querySelector('kat-dropdown[name="accountType"]');
        return dd ? dd.value : null;
    }''')
    if cur_val == acct_value:
        return
    # Snapshot first row before clicking Search so we can detect reload
    page.evaluate('''() => {
        const dd = document.querySelector('kat-dropdown[name="accountType"]');
        const btn = dd.shadowRoot.querySelector('button, [role="button"], .select-header, .header-row') || dd;
        btn.click();
    }''')
    page.wait_for_timeout(350)
    ok = page.evaluate('''(val) => {
        const dd = document.querySelector('kat-dropdown[name="accountType"]');
        const opt = Array.from(dd.shadowRoot.querySelectorAll('kat-option, [role="option"], [value], [data-value]'))
            .find(o => o.getAttribute('value') === val || o.getAttribute('data-value') === val);
        if (opt) { opt.click(); return true; }
        return false;
    }''', acct_value)
    if not ok:
        raise RuntimeError(f"Account type {acct_value!r} not found in past-settlements dropdown")
    page.wait_for_timeout(350)
    page.locator('kat-button[label="Search"], kat-button.search-button').first.click()
    page.wait_for_timeout(2600)

def _read_past_rows(page):
    return page.evaluate('''() => {
        const dd = document.querySelector('kat-dropdown[name="accountType"]');
        const acctVal = dd ? dd.value : 'PAYABLE';
        const acctOpts = dd && dd.options ? dd.options : [{ name: 'Standard Orders', value: 'PAYABLE' }];
        const trs = Array.from(document.querySelectorAll('table tr')).slice(1);
        const rows = trs.map((tr, idx) => {
            const tds = Array.from(tr.querySelectorAll('td'));
            const dlBtn = tr.querySelector('kat-dropdown-button');
            const reqBtn = tr.querySelector('kat-button');
            return {
                row_idx: idx,
                cells: tds.map(td => (td.innerText || '').trim().replace(/\s+/g, ' ')),
                dl_options: dlBtn ? dlBtn.options : null,
                req_label: reqBtn ? reqBtn.getAttribute('label') : null,
            };
        }).filter(r => r.cells.length >= 7);
        return { acct_val: acctVal, acct_opts: acctOpts, rows };
    }''')

def _select_statement_view_period(page, host, acct_value, period_text):
    if "/payments/dashboard/" not in page.url or not page.url.startswith(host):
        page.goto(f"{host}/payments/dashboard/index.html", wait_until="domcontentloaded", timeout=30000)
        page.wait_for_timeout(2600)
        _check_auth_or_captcha(page)

    # 1. Select Account Type dropdown (the kat-dropdown containing PAYABLE / INVOICING options)
    acct_changed = page.evaluate('''(targetVal) => {
        const dds = Array.from(document.querySelectorAll('kat-dropdown'));
        const dd = dds.find(d => d.options && d.options.some(o => o.value === 'PAYABLE' || o.value === 'INVOICING'));
        if (!dd) return { ok: false, reason: 'no_acct_dd' };
        if (dd.value === targetVal) return { ok: true, changed: false };
        const btn = dd.shadowRoot.querySelector('button, [role="button"], .select-header, .header-row') || dd;
        btn.click();
        return { ok: true, changed: true };
    }''', acct_value)
    if acct_changed.get("changed"):
        page.wait_for_timeout(350)
        page.evaluate('''(targetVal) => {
            const dds = Array.from(document.querySelectorAll('kat-dropdown'));
            const dd = dds.find(d => d.options && d.options.some(o => o.value === 'PAYABLE' || o.value === 'INVOICING'));
            const opt = Array.from(dd.shadowRoot.querySelectorAll('kat-option, [role="option"], [value], [data-value]'))
                .find(o => o.getAttribute('value') === targetVal || o.getAttribute('data-value') === targetVal);
            if (opt) opt.click();
        }''', acct_value)
        page.wait_for_timeout(2400)

    # 2. Select Settlement Period dropdown (the kat-dropdown whose options contain '–')
    norm_target = period_text.replace("—", "–").replace(" - ", " – ").strip()
    page.evaluate('''() => {
        const dds = Array.from(document.querySelectorAll('kat-dropdown'));
        const dd = dds.find(d => d.options && d.options.some(o => (o.name || '').includes('–') || (o.name || '').includes(' - ')));
        if (!dd) throw new Error('Period dropdown not found on Statement View');
        const btn = dd.shadowRoot.querySelector('button, [role="button"], .select-header, .header-row') || dd;
        btn.click();
    }''')
    page.wait_for_timeout(400)
    picked = page.evaluate('''(target) => {
        const dds = Array.from(document.querySelectorAll('kat-dropdown'));
        const dd = dds.find(d => d.options && d.options.some(o => (o.name || '').includes('–') || (o.name || '').includes(' - ')));
        const norm = s => (s || '').replace(/—/g, '–').replace(/\s+/g, ' ').trim();
        const opts = Array.from(dd.shadowRoot.querySelectorAll('kat-option, [role="option"], [value], [data-value]'));
        const match = opts.find(o => norm(o.textContent) === norm(target));
        if (!match) {
            return { ok: false, avail: opts.slice(0, 15).map(o => norm(o.textContent)) };
        }
        match.click();
        return { ok: true, text: norm(match.textContent) };
    }''', norm_target)
    if not picked["ok"]:
        raise RuntimeError(f"Period {period_text!r} not found in Statement View dropdown: {picked['avail']}")

    # Wait until .print-margin updates to reflect the selected period
    for _ in range(25):
        page.wait_for_timeout(300)
        pm_txt = page.evaluate('''() => {
            const pm = document.querySelector('.print-margin');
            return pm ? pm.innerText : '';
        }''')
        if norm_target in pm_txt.replace("—", "–"):
            break
    page.wait_for_timeout(600)

    return page.evaluate('''() => {
        const pm = document.querySelector('.print-margin');
        if (!pm) return { ok: false, rows: [], text: '' };
        const rows = Array.from(pm.querySelectorAll(
            '.print-primary-breakdown, .print-secondary-breakdown, .print-tertiary-breakdown, .group-messages'
        )).map(el => ({
            cls: el.className || '',
            text: (el.innerText || '').trim().replace(/\s+/g, ' ')
        }));
        return { ok: true, rows, text: pm.innerText };
    }''')
"""


# ─── Marketplace Scan & Download ─────────────────────────────────────────────

def scan_marketplace(
    cfg: MarketplaceConfig,
    local_by_domain: Dict[str, List[LocalPeriod]],
    since_date: dt.date,
    until_date: Optional[dt.date],
    account_types_filter: Optional[List[str]],
    period_filter: Optional[dt.date],
) -> List[Dict[str, Any]]:
    code = _DAEMON_HELPERS + rf"""
page = _get_amz_page()
host = {cfg.host!r}
switcher_name = {cfg.switcher_name!r}
acct_filter = {account_types_filter!r}

_switch_marketplace(page, host, switcher_name)
first = _read_past_rows(page)
acct_opts = first["acct_opts"]
tables = []
for opt in acct_opts:
    val = opt.get("value")
    if acct_filter and val not in acct_filter:
        continue
    _select_past_account_type(page, val)
    data = _read_past_rows(page)
    tables.append({{"account_type": val, "account_type_name": opt.get("name", val), "rows": data["rows"]}})
result = tables
"""
    tables = daemon_exec(code, timeout=120.0)
    local_list = local_by_domain.get(cfg.domain, [])
    entries: List[Dict[str, Any]] = []

    for tbl in tables:
        acct_val = tbl["account_type"]
        acct_name = tbl["account_type_name"]
        rows = tbl["rows"]
        for idx, row in enumerate(rows):
            period_text = row["cells"][0]
            parsed_range = parse_period_range(period_text, cfg.date_order)
            if parsed_range is None:
                continue  # Skip open "... – Present" row
            ui_start, ui_end = parsed_range
            if ui_end < since_date:
                continue
            if until_date is not None and ui_end > until_date:
                continue
            if period_filter is not None and abs((ui_end - period_filter).days) > 1:
                continue

            ui_begin = parse_begin_cell(row["cells"][1])
            ui_expenses = abs(parse_money(row["cells"][4]))
            ui_others = abs(parse_money(row["cells"][5]))
            ui_payout = parse_money(row["cells"][6])

            # Next chronological row is idx - 1 (table is newest-first; includes Present row!)
            next_row_begin = parse_begin_cell(rows[idx - 1]["cells"][1]) if idx > 0 else None

            matched = match_local_period(local_list, ui_start, ui_end, ui_expenses)
            issues: List[str] = []
            if matched is None:
                status = "missing_both"
            else:
                if matched.pdf_path is None:
                    issues.append("missing_pdf")
                else:
                    # Check if existing PDF filename has wrong balance-end or expenses
                    pm = matched.pdf_meta
                    if pm is not None:
                        exp_bal_end = ui_others
                        actual_bal_end = pm["balance_end"] or Decimal("0")
                        if abs(exp_bal_end - actual_bal_end) > Decimal("0.02"):
                            issues.append(f"pdf_balance_end_mismatch(file={actual_bal_end},live={exp_bal_end})")
                        if abs(pm["expenses"] - ui_expenses) > Decimal("0.02"):
                            issues.append(f"pdf_expenses_mismatch(file={pm['expenses']},live={ui_expenses})")
                txt_err = check_txt_integrity(matched, ui_start, ui_end, ui_payout)
                if txt_err:
                    issues.append(txt_err)
                status = "ok" if not issues else ",".join(issues)

            entries.append({
                "domain": cfg.domain,
                "account_type": acct_val,
                "account_type_name": acct_name,
                "row_idx": row["row_idx"],
                "period_text": period_text,
                "ui_start": ui_start.isoformat(),
                "ui_end": ui_end.isoformat(),
                "begin_text": row["cells"][1],
                "expenses": str(ui_expenses),
                "others_reserve": str(ui_others),
                "payout": str(ui_payout),
                "currency": cfg.currency,
                "next_row_begin": {
                    "has_paid_to_amazon": next_row_begin["has_paid_to_amazon"],
                    "effective_begin": str(next_row_begin["effective_begin"]),
                } if next_row_begin else None,
                "has_flat_v2": bool(row.get("dl_options")),
                "req_label": row.get("req_label"),
                "status": status,
                "local_pdf": str(matched.pdf_path) if matched and matched.pdf_path else None,
                "local_txt": str(matched.txt_path) if matched and matched.txt_path else None,
            })

    return entries


def download_for_marketplace(
    cfg: MarketplaceConfig,
    entries: List[Dict[str, Any]],
    local_by_domain: Dict[str, List[LocalPeriod]],
    output_dir: Path,
    force: bool = False,
    dry_run: bool = False,
    txt_only: bool = False,
    pdf_only: bool = False,
    fix_issues: bool = True,
) -> List[Dict[str, Any]]:
    """Download missing/flagged (or --force) settlements for a single marketplace."""
    to_fetch: List[Dict[str, Any]] = []
    results: List[Dict[str, Any]] = []

    for e in entries:
        st = e["status"]
        need_txt = (not pdf_only) and (force or "missing_both" in st or "missing_txt" in st or (fix_issues and "txt_" in st))
        need_pdf = (not txt_only) and (force or "missing_both" in st or "missing_pdf" in st or (fix_issues and "pdf_" in st))
        if not need_txt and not need_pdf:
            results.append({
                "domain": cfg.domain,
                "account_type": e["account_type"],
                "period_text": e["period_text"],
                "action": "skipped_ok",
                "pdf": e["local_pdf"],
                "txt": e["local_txt"],
            })
            continue
        item = dict(e)
        item["need_txt"] = need_txt
        item["need_pdf"] = need_pdf
        to_fetch.append(item)

    if not to_fetch:
        return results

    if dry_run:
        for item in to_fetch:
            results.append({
                "domain": cfg.domain,
                "account_type": item["account_type"],
                "period_text": item["period_text"],
                "action": "dry_run_would_download",
                "need_txt": item["need_txt"],
                "need_pdf": item["need_pdf"],
                "reason": item["status"],
            })
        return results

    # Process oldest-first so timeline continuity adjustments chain cleanly!
    to_fetch.sort(key=lambda x: (x["account_type"], x["ui_end"]))

    tmp_dir = Path(tempfile.mkdtemp(prefix=f"amz_pay_{cfg.domain}_"))
    try:
        # Group by account_type to minimize tab/dropdown switches
        by_acct: Dict[str, List[Dict[str, Any]]] = {}
        for item in to_fetch:
            by_acct.setdefault(item["account_type"], []).append(item)

        for acct_val, items in by_acct.items():
            # Step 1: Download all needed Flat File V2 .txt files from /payments/past-settlements
            txt_jobs = [
                {"period_text": it["period_text"], "tmp_name": f"{idx}.txt"}
                for idx, it in enumerate(items) if it["need_txt"]
            ]
            txt_map: Dict[str, Dict[str, Any]] = {}
            if txt_jobs:
                code_txt = _DAEMON_HELPERS + rf"""
page = _get_amz_page()
host = {cfg.host!r}
switcher_name = {cfg.switcher_name!r}
acct_val = {acct_val!r}
jobs = {txt_jobs!r}
tmp_dir = {str(tmp_dir)!r}

_switch_marketplace(page, host, switcher_name)
if "/payments/past-settlements" not in page.url:
    page.goto(f"{{host}}/payments/past-settlements", wait_until="domcontentloaded", timeout=30000)
    page.wait_for_timeout(2400)
    _check_auth_or_captcha(page)
_select_past_account_type(page, acct_val)

out = []
for job in jobs:
    target_period = job["period_text"]
    # Find row index by matching col 0 text
    def _find_row():
        return page.evaluate('''(p) => {{
            const trs = Array.from(document.querySelectorAll('table tr')).slice(1);
            for (let i = 0; i < trs.length; i++) {{
                const td0 = trs[i].querySelector('td');
                if (td0 && td0.innerText.trim().replace(/\s+/g, ' ') === p) {{
                    const dlBtn = trs[i].querySelector('kat-dropdown-button');
                    const reqBtn = trs[i].querySelector('kat-button');
                    return {{
                        idx: i,
                        has_dl: !!dlBtn,
                        req_label: reqBtn ? reqBtn.getAttribute('label') : null
                    }};
                }}
            }}
            return null;
        }}''', target_period)

    info = _find_row()
    if info is None:
        out.append({{"period_text": target_period, "ok": False, "error": "row_not_found"}})
        continue

    # If older settlement needs 'Request Report' first, click and poll briefly
    if not info["has_dl"] and info.get("req_label") == "Request Report":
        page.evaluate('''(idx) => {{
            const tr = document.querySelectorAll('table tr')[idx + 1];
            const btn = tr.querySelector('kat-button[label="Request Report"]');
            if (btn) btn.click();
        }}''', info["idx"])
        for _ in range(12):
            page.wait_for_timeout(3000)
            page.reload(wait_until="domcontentloaded", timeout=30000)
            page.wait_for_timeout(2000)
            _select_past_account_type(page, acct_val)
            info = _find_row()
            if info and info["has_dl"]:
                break

    if not info or not info["has_dl"]:
        out.append({{"period_text": target_period, "ok": False, "error": f"download_button_unavailable({{info}})"}})
        continue

    with page.expect_download(timeout=30000) as dl_ctx:
        page.evaluate('''(idx) => {{
            const tr = document.querySelectorAll('table tr')[idx + 1];
            const btn = tr.querySelector('kat-dropdown-button');
            const primary = btn.shadowRoot.querySelector('button.button, button:first-of-type');
            primary.click();
        }}''', info["idx"])
    dl = dl_ctx.value
    dest = _os.path.join(tmp_dir, job["tmp_name"])
    dl.save_as(dest)
    out.append({{"period_text": target_period, "ok": True, "tmp_path": dest, "suggested": dl.suggested_filename}})
result = out
"""
                for r in daemon_exec(code_txt, timeout=160.0):
                    txt_map[r["period_text"]] = r

            # Step 2: Capture Statement View .print-margin + Page.printToPDF for all needed PDFs
            pdf_jobs = [
                {"period_text": it["period_text"], "tmp_name": f"{idx}.pdf"}
                for idx, it in enumerate(items) if it["need_pdf"]
            ]
            pdf_map: Dict[str, Dict[str, Any]] = {}
            if pdf_jobs:
                code_pdf = _DAEMON_HELPERS + rf"""
page = _get_amz_page()
host = {cfg.host!r}
switcher_name = {cfg.switcher_name!r}
acct_val = {acct_val!r}
jobs = {pdf_jobs!r}
tmp_dir = {str(tmp_dir)!r}

_switch_marketplace(page, host, switcher_name)
out = []
cdp = ctx.new_cdp_session(page)
try:
    for job in jobs:
        target_period = job["period_text"]
        pm = _select_statement_view_period(page, host, acct_val, target_period)
        if not pm.get("ok"):
            out.append({{"period_text": target_period, "ok": False, "error": "print_margin_missing"}})
            continue
        pdf_res = cdp.send("Page.printToPDF", {{
            "displayHeaderFooter": True,
            "printBackground": False,
            "preferCSSPageSize": True,
        }})
        dest = _os.path.join(tmp_dir, job["tmp_name"])
        with open(dest, "wb") as f:
            f.write(_b64.b64decode(pdf_res["data"]))
        out.append({{"period_text": target_period, "ok": True, "tmp_path": dest, "rows": pm["rows"], "text": pm["text"]}})
finally:
    cdp.detach()
result = out
"""
                for r in daemon_exec(code_pdf, timeout=160.0):
                    pdf_map[r["period_text"]] = r

            # Step 3: Validate, derive exact canonical filenames, and save atomically
            for it in items:
                p_text = it["period_text"]
                ui_start = parse_iso_date(it["ui_start"])
                ui_end = parse_iso_date(it["ui_end"])
                ui_exp = Decimal(it["expenses"])
                ui_payout = Decimal(it["payout"])

                local_list = local_by_domain.setdefault(cfg.domain, [])
                matched = match_local_period(local_list, ui_start, ui_end, ui_exp)
                fn_start, fn_end, date_note = adjust_dates_for_continuity(
                    local_list, ui_start, ui_end, acct_val, matched
                )
                year_dir = output_dir / f"{fn_end.year:04d}"
                year_dir.mkdir(parents=True, exist_ok=True)

                rec_out: Dict[str, Any] = {
                    "domain": cfg.domain,
                    "account_type": acct_val,
                    "period_text": p_text,
                    "fn_start": fn_start.isoformat(),
                    "fn_end": fn_end.isoformat(),
                    "date_note": date_note,
                    "action": "downloaded",
                }

                # Save .txt
                saved_txt: Optional[Path] = matched.txt_path if matched else None
                saved_txt_meta: Optional[Dict[str, Any]] = matched.txt_meta if matched else None
                if it["need_txt"]:
                    tr = txt_map.get(p_text, {"ok": False, "error": "missing_result"})
                    if not tr.get("ok"):
                        rec_out["txt_error"] = tr.get("error")
                    else:
                        tmp_txt = Path(tr["tmp_path"])
                        meta = parse_txt_metadata(tmp_txt)
                        if not meta.get("valid"):
                            rec_out["txt_error"] = meta.get("error")
                        else:
                            # Cross-check downloaded .txt matches the period & payout
                            if meta["end_utc_date"] and abs((meta["end_utc_date"] - ui_end).days) > 2:
                                rec_out["txt_error"] = (
                                    f"Downloaded .txt end_utc={meta['end_utc_date']} != ui_end={ui_end}; refusing to save"
                                )
                            elif ui_payout >= 0 and abs(meta["total_amount"] - ui_payout) > Decimal("0.05"):
                                rec_out["txt_error"] = (
                                    f"Downloaded .txt total={meta['total_amount']} != ui_payout={ui_payout}; refusing to save"
                                )
                            else:
                                dst_txt = year_dir / f"payment_{cfg.domain}_{fmt_ymd_underscore(fn_start)}__to__{fmt_ymd_underscore(fn_end)}.txt"
                                shutil.copy2(tmp_txt, dst_txt)
                                saved_txt = dst_txt
                                saved_txt_meta = meta
                                rec_out["txt_path"] = str(dst_txt)
                                rec_out["settlement_id"] = meta["settlement_id"]

                # Save .pdf
                saved_pdf: Optional[Path] = matched.pdf_path if matched else None
                if it["need_pdf"]:
                    pr = pdf_map.get(p_text, {"ok": False, "error": "missing_result"})
                    if not pr.get("ok"):
                        rec_out["pdf_error"] = pr.get("error")
                    else:
                        stmt = parse_print_margin_rows(pr["rows"])
                        next_begin = None
                        if it.get("next_row_begin"):
                            next_begin = {
                                "has_paid_to_amazon": it["next_row_begin"]["has_paid_to_amazon"],
                                "effective_begin": Decimal(it["next_row_begin"]["effective_begin"]),
                            }
                        pdf_name, pdf_meta = build_pdf_filename(cfg, fn_start, fn_end, stmt, next_begin)
                        dst_pdf = year_dir / pdf_name
                        shutil.copy2(Path(pr["tmp_path"]), dst_pdf)
                        # If replacing an existing PDF with a different (corrected) filename for the same period,
                        # remove the stale wrong-named PDF cleanly after the new one is written.
                        if matched and matched.pdf_path and matched.pdf_path.resolve() != dst_pdf.resolve() and matched.pdf_path.exists():
                            rec_out["replaced_old_pdf"] = str(matched.pdf_path)
                            matched.pdf_path.unlink()
                        saved_pdf = dst_pdf
                        rec_out["pdf_path"] = str(dst_pdf)
                        rec_out["pdf_meta"] = pdf_meta

                # Update in-memory local index so subsequent periods in this run see it
                if matched is None:
                    local_list.append(LocalPeriod(
                        domain=cfg.domain,
                        fn_start=fn_start,
                        fn_end=fn_end,
                        pdf_path=saved_pdf,
                        txt_path=saved_txt,
                        txt_meta=saved_txt_meta,
                    ))
                    local_list.sort(key=lambda r: (r.fn_start, r.fn_end))
                else:
                    matched.pdf_path = saved_pdf
                    matched.txt_path = saved_txt
                    matched.txt_meta = saved_txt_meta

                results.append(rec_out)
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)

    return results


# ─── Local Audit ─────────────────────────────────────────────────────────────

def run_local_audit(output_dir: Path, include_all: bool = False) -> Dict[str, Any]:
    """Run check_amz_payments.py plus .txt/.pdf cross-verification."""
    local_by_domain = index_local_reports(output_dir)
    pair_issues: List[Dict[str, Any]] = []
    for dom, recs in sorted(local_by_domain.items()):
        for r in recs:
            if not include_all and r.fn_end < (dt.date.today().replace(day=1) - dt.timedelta(days=31)):
                continue
            if r.pdf_path is None:
                pair_issues.append({"domain": dom, "period": f"{r.fn_start}..{r.fn_end}", "issue": "missing_pdf", "txt": str(r.txt_path)})
            if r.txt_path is None:
                pair_issues.append({"domain": dom, "period": f"{r.fn_start}..{r.fn_end}", "issue": "missing_txt", "pdf": str(r.pdf_path)})
            elif r.txt_meta and not r.txt_meta.get("valid"):
                pair_issues.append({"domain": dom, "period": f"{r.fn_start}..{r.fn_end}", "issue": f"invalid_txt:{r.txt_meta.get('error')}", "txt": str(r.txt_path)})
            elif r.txt_meta and r.txt_meta.get("end_utc_date"):
                if abs((r.txt_meta["end_utc_date"] - r.fn_end).days) > 2:
                    pair_issues.append({
                        "domain": dom,
                        "period": f"{r.fn_start}..{r.fn_end}",
                        "issue": f"txt_date_mismatch(txt_end={r.txt_meta['end_utc_date']},fn_end={r.fn_end})",
                        "txt": str(r.txt_path),
                    })

    check_report = None
    if CHECK_SCRIPT_PATH.exists():
        sys.path.insert(0, str(CHECK_SCRIPT_PATH.parent))
        import check_amz_payments  # type: ignore
        rep = check_amz_payments.analyze_folder(
            str(output_dir), print_report=False, include_all=include_all
        )
        check_report = {
            "scanned_pdf_count": rep.scanned_pdf_count,
            "analyzed_pdf_count": rep.analyzed_pdf_count,
            "invalid_files": [vars(x) for x in rep.invalid_files],
            "timeline_issues": [vars(x) for x in rep.timeline_issues],
            "amount_issues": [vars(x) for x in rep.amount_issues],
        }

    return {"pair_issues": pair_issues, "check_amz_payments": check_report}


# ─── CLI Entrypoint ──────────────────────────────────────────────────────────

def resolve_domains(domains_arg: str, region_arg: str) -> List[MarketplaceConfig]:
    if domains_arg.strip():
        out: List[MarketplaceConfig] = []
        for tok in domains_arg.split(","):
            d = tok.strip().lower()
            if not d:
                continue
            if d not in MARKETPLACES:
                raise SystemExit(f"Unknown domain {d!r}. Allowed: {', '.join(DEFAULT_DOMAIN_ORDER)}")
            out.append(MARKETPLACES[d])
        return out
    reg = region_arg.strip().lower()
    if reg == "all":
        return [MARKETPLACES[d] for d in DEFAULT_DOMAIN_ORDER]
    if reg in ("na", "eu", "jp"):
        return [MARKETPLACES[d] for d in DEFAULT_DOMAIN_ORDER if MARKETPLACES[d].region == reg]
    raise SystemExit(f"Unknown --region {region_arg!r}; expected all, na, eu, or jp.")


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Download Amazon Seller Central payment reports (.txt Flat File V2 + .pdf Payment Statement) via Chrome CDP daemon."
    )
    sub = p.add_subparsers(dest="cmd", required=True)

    def add_common(sp: argparse.ArgumentParser) -> None:
        sp.add_argument("--output-dir", type=Path, default=DEFAULT_OUTPUT_DIR, help="Root amazon-payments directory")
        sp.add_argument("--domains", type=str, default="", help="Comma-separated domains (e.g. com,ca,fr,de,co.uk)")
        sp.add_argument("--region", type=str, default="all", help="Region filter: all, na, eu, jp (default: all)")
        sp.add_argument("--account-types", type=str, default="", help="Comma-separated account types (e.g. PAYABLE,INVOICING; default: all available)")
        sp.add_argument(
            "--since",
            type=parse_iso_date,
            default=(dt.date.today() - dt.timedelta(days=90)),
            help="Include closed settlements with end date >= YYYY-MM-DD (default: 90 days ago)",
        )
        sp.add_argument("--until", type=parse_iso_date, default=None, help="Optional upper bound on settlement end date (YYYY-MM-DD)")
        sp.add_argument("--period", type=parse_iso_date, default=None, help="Target a single settlement by its end date YYYY-MM-DD (±1 day)")

    sp_scan = sub.add_parser("scan", help="Scan Seller Central past settlements and compare against local files (read-only).")
    add_common(sp_scan)

    sp_dl = sub.add_parser("download", help="Download missing/flagged (or --force) .txt + .pdf payment reports.")
    add_common(sp_dl)
    sp_dl.add_argument("--force", action="store_true", help="Re-download even if local .txt and .pdf already exist.")
    sp_dl.add_argument("--no-fix-issues", action="store_true", help="Do not auto-repair existing corrupt .txt or mismatched .pdf filenames.")
    sp_dl.add_argument("--dry-run", action="store_true", help="Show what would be downloaded without writing files.")
    sp_dl.add_argument("--txt-only", action="store_true", help="Download only .txt Flat File V2 reports.")
    sp_dl.add_argument("--pdf-only", action="store_true", help="Download only .pdf Payment Statements.")
    sp_dl.add_argument("--skip-audit", action="store_true", help="Skip running local audit after download.")

    sp_audit = sub.add_parser("audit", help="Run local .txt/.pdf pairing check and check_amz_payments.py.")
    sp_audit.add_argument("--output-dir", type=Path, default=DEFAULT_OUTPUT_DIR)
    sp_audit.add_argument("--all", action="store_true", help="Audit all historical files (default: recent window).")
    return p


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()

    if args.cmd == "audit":
        rep = run_local_audit(args.output_dir, include_all=args.all)
        print(json.dumps(rep, ensure_ascii=False, indent=2))
        return 0

    cfgs = resolve_domains(args.domains, args.region)
    acct_filter = [x.strip().upper() for x in args.account_types.split(",") if x.strip()] or None
    local_by_domain = index_local_reports(args.output_dir)

    try:
        if args.cmd == "scan":
            all_entries: List[Dict[str, Any]] = []
            for cfg in cfgs:
                all_entries.extend(scan_marketplace(
                    cfg, local_by_domain, args.since, args.until, acct_filter, args.period
                ))
            summary = {
                "since": args.since.isoformat(),
                "total_rows": len(all_entries),
                "ok": sum(1 for e in all_entries if e["status"] == "ok"),
                "needs_action": [e for e in all_entries if e["status"] != "ok"],
                "all_rows": all_entries,
            }
            print(json.dumps(summary, ensure_ascii=False, indent=2))
            return 0

        if args.cmd == "download":
            dl_results: List[Dict[str, Any]] = []
            for cfg in cfgs:
                entries = scan_marketplace(
                    cfg, local_by_domain, args.since, args.until, acct_filter, args.period
                )
                dl_results.extend(download_for_marketplace(
                    cfg,
                    entries,
                    local_by_domain,
                    args.output_dir,
                    force=args.force,
                    dry_run=args.dry_run,
                    txt_only=args.txt_only,
                    pdf_only=args.pdf_only,
                    fix_issues=not args.no_fix_issues,
                ))
            out: Dict[str, Any] = {
                "since": args.since.isoformat(),
                "results": dl_results,
            }
            if not args.dry_run and not args.skip_audit:
                out["audit"] = run_local_audit(args.output_dir, include_all=False)
            print(json.dumps(out, ensure_ascii=False, indent=2))
            return 0

    except AuthOrCaptchaBlockedError as ex:
        print(str(ex), file=sys.stderr)
        return 42

    return 0


if __name__ == "__main__":
    sys.exit(main())
