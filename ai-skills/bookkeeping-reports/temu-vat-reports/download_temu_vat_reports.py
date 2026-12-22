#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Download monthly Temu EU VAT Transactions Reports across all brands and active EU
marketplaces via the user's already-running Google Chrome using the persistent
single-Allow CDP daemon (`/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py`).

Critical Temu Seller Center switching rule (verified live 2026-12-22):
  - Switching marketplace country (`[class*="-xLAjgVe"]`) ALWAYS resets the active
    brand/store back to `Icinger Power`.
  - Switching brand (`Switch stores` modal) PRESERVES the active marketplace country.
  - Therefore, ALWAYS iterate outer=country, inner=brand, and assert both after every switch.

Strict safety rules:
  - Never calls `browser.close()` and never closes existing user tabs.
  - Aborts immediately (exit code 42) if redirected to `login.html` or a CAPTCHA/verification gate.
  - Never saves 0-row (header-only) CSV reports into the bookkeeping directory.

Usage:
  download_temu_vat_reports.py scan     --month YYYY-MM [--brands ...] [--countries ...]
  download_temu_vat_reports.py request  --month YYYY-MM [--pairs CC:Brand ...] [--force]
  download_temu_vat_reports.py download --month YYYY-MM [--pairs CC:Brand ...] [--require-invoice] [--force]
  download_temu_vat_reports.py sync     --month YYYY-MM [--wait-secs 180] [--require-invoice] [--force]
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

CREATE_PAGE_DIR = Path("/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page")
if str(CREATE_PAGE_DIR) not in sys.path:
    sys.path.insert(0, str(CREATE_PAGE_DIR))

from chrome_daemon import send_cmd  # noqa: E402

DEFAULT_OUTPUT_DIR = Path("/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/temu-vat-reports")
DEFAULT_BRAND = "Icinger Power"
DEFAULT_COUNTRY = "FR"

# Known flag asset URLs (without query string) -> ISO country code
FLAG_TO_CC: Dict[str, str] = {
    "https://aimg.kwcdn.com/upload_aimg/temu/af7b7479-f0da-41ff-8c42-c95d5df23074.png.slim.png": "DE",
    "https://aimg.kwcdn.com/upload_aimg/temu/d97e15e1-b9e7-49d4-af24-6bb8f8aeb0f8.png.slim.png": "FR",
    "https://aimg.kwcdn.com/upload_aimg/temu/2e101239-a726-4c20-b612-f2ab453adb2d.png.slim.png": "IT",
    "https://aimg.kwcdn.com/upload_aimg/temu/41f64098-fbdd-454d-bb8a-e27141e0de5a.png.slim.png": "ES",
    "https://aimg.kwcdn.com/upload_aimg/temu/7d4aac64-275b-4ae3-a6e2-7ebb215b2211.png.slim.png": "GB",
    "https://aimg.kwcdn.com/upload_aimg/temu/f7e8fd16-a112-4321-97fc-5504cde47452.png.slim.png": "NL",
    "https://aimg.kwcdn.com/upload_aimg/temu/e848f3dd-33e5-460c-9665-82499bc7f494.png.slim.png": "PT",
    "https://aimg.kwcdn.com/upload_aimg/temu/93644606-1bc2-443e-b846-b6f277a5980f.png.slim.png": "PL",
    "https://aimg.kwcdn.com/upload_aimg/temu/c8387036-56eb-4d4b-9a2d-6d302ce80824.png.slim.png": "SE",
}

MARKET_LABEL_TO_CC: Dict[str, str] = {
    "Marketplace in Germany": "DE",
    "Marketplace in France": "FR",
    "Marketplace in Italy": "IT",
    "Marketplace in Spain": "ES",
    "Marketplace in United Kingdom": "GB",
    "Marketplace in Netherlands": "NL",
    "Marketplace in Portugal": "PT",
    "Marketplace in Poland": "PL",
    "Marketplace in Sweden": "SE",
    "Marketplace in Belgium": "BE",
    "Marketplace in Austria": "AT",
}
CC_TO_MARKET_LABEL: Dict[str, str] = {v: k for k, v in MARKET_LABEL_TO_CC.items()}

MONTH_PICKER_LABELS: Dict[int, str] = {
    1: "Jan", 2: "Feb", 3: "Mar", 4: "Apr", 5: "May", 6: "June",
    7: "Jul", 8: "Aug", 9: "Sep", 10: "Oct", 11: "Nov", 12: "Dec",
}
MONTH_ANALYTICS_LABELS: Dict[int, str] = {
    1: "Jan", 2: "Feb", 3: "Mar", 4: "Apr", 5: "May", 6: "Jun",
    7: "Jul", 8: "Aug", 9: "Sep", 10: "Oct", 11: "Nov", 12: "Dec",
}
MONTH_RANGE_PREFIX: Dict[int, str] = {
    1: "Jan 1,", 2: "Feb 1,", 3: "Mar 1,", 4: "Apr 1,", 5: "May 1,", 6: "Jun 1,",
    7: "Jul 1,", 8: "Aug 1,", 9: "Sep 1,", 10: "Oct 1,", 11: "Nov 1,", 12: "Dec 1,",
}

INVOICE_HEADER_CANDIDATES = {
    "ID DE FACTURE",
    "RECHNUNGSNUMMER",
    "INVOICE NUMBER",
    "ID FATTURA",
    "NUMERO FATTURA",
    "NÚMERO DE FACTURA",
}


class AuthOrCaptchaBlockedError(RuntimeError):
    """Raised immediately (exit code 42) on login wall or anti-bot challenge."""


def slugify_brand(brand: str) -> str:
    slug = re.sub(r"[^a-z0-9]+", "-", brand.strip().lower()).strip("-")
    return slug or "store"


def target_csv_path(output_dir: Path, cc: str, brand: str, year: int, month: int) -> Path:
    cc_up = cc.strip().upper()
    if cc_up == DEFAULT_COUNTRY and brand.strip().lower() == DEFAULT_BRAND.lower():
        filename = f"temu-vat-eu-{year:04d}-{month:02d}.csv"
    else:
        filename = f"temu-vat-eu-{cc_up.lower()}-{slugify_brand(brand)}-{year:04d}-{month:02d}.csv"
    return output_dir / f"{year:04d}" / filename


def parse_month_arg(month_str: str) -> Tuple[int, int]:
    m = re.fullmatch(r"(\d{4})-(\d{2})", month_str.strip())
    if not m:
        raise argparse.ArgumentTypeError(f"Invalid --month {month_str!r}; expected YYYY-MM (e.g. 2026-11).")
    year, month = int(m.group(1)), int(m.group(2))
    if not (2020 <= year <= 2099 and 1 <= month <= 12):
        raise argparse.ArgumentTypeError(f"Out-of-range --month {month_str!r}.")
    return year, month


def parse_pairs_arg(pairs_str: str) -> List[Tuple[str, str]]:
    out: List[Tuple[str, str]] = []
    for item in pairs_str.split(","):
        item = item.strip()
        if not item:
            continue
        if ":" not in item:
            raise argparse.ArgumentTypeError(f"Invalid pair {item!r}; expected CC:Brand (e.g. DE:Musuly).")
        cc, brand = item.split(":", 1)
        out.append((cc.strip().upper(), brand.strip()))
    return out


def inspect_csv_file(path: Path) -> Dict[str, Any]:
    raw = path.read_bytes()
    text = raw.decode("utf-8-sig")
    rows = list(csv.reader(text.splitlines()))
    if not rows:
        return {"bytes": len(raw), "cols": 0, "data_rows": 0, "invoiced_rows": 0, "header_0": None}
    header = [h.strip() for h in rows[0]]
    data_rows = [r for r in rows[1:] if any(cell.strip() for cell in r)]
    inv_idx = None
    for idx, col in enumerate(header):
        if col.upper() in INVOICE_HEADER_CANDIDATES:
            inv_idx = idx
            break
    if inv_idx is None and len(header) >= 23:
        inv_idx = 22  # Standard 0-based position of invoice ID across all EU locales
    invoiced_rows = 0
    if inv_idx is not None:
        for r in data_rows:
            if inv_idx < len(r) and r[inv_idx].strip():
                invoiced_rows += 1
    return {
        "bytes": len(raw),
        "cols": len(header),
        "header_0": header[0] if header else None,
        "data_rows": len(data_rows),
        "invoiced_rows": invoiced_rows,
    }


def daemon_exec(code: str, timeout: float = 170.0) -> Any:
    resp = send_cmd({"action": "exec", "code": code}, timeout=timeout)
    if not resp.get("ok"):
        err = resp.get("traceback") or resp.get("error") or "Daemon exec failed"
        if "AUTH_OR_CAPTCHA_BLOCKED:" in err:
            raise AuthOrCaptchaBlockedError(err)
        raise RuntimeError(err)
    return resp.get("result")


# Shared Python helper injected into chrome_daemon exec calls.
_DAEMON_HELPERS = rf"""
FLAG_TO_CC = {FLAG_TO_CC!r}
MARKET_LABEL_TO_CC = {MARKET_LABEL_TO_CC!r}
CC_TO_MARKET_LABEL = {CC_TO_MARKET_LABEL!r}
MONTH_PICKER_LABELS = {MONTH_PICKER_LABELS!r}
MONTH_ANALYTICS_LABELS = {MONTH_ANALYTICS_LABELS!r}
MONTH_RANGE_PREFIX = {MONTH_RANGE_PREFIX!r}

def _get_temu_page():
    page = state.get("temu_tax_page")
    if page is None or page.is_closed():
        matches = [p for p in ctx.pages if "seller-eu.temu.com" in p.url and "login.html" not in p.url]
        if matches:
            tax_matches = [p for p in matches if "tax-document-library.html" in p.url]
            page = tax_matches[0] if tax_matches else matches[0]
        else:
            page = ctx.new_page()
            page.goto("https://seller-eu.temu.com/tax-document-library.html", wait_until="domcontentloaded", timeout=30000)
            page.wait_for_timeout(1600)
        state["temu_tax_page"] = page
    page.set_default_timeout(10000)
    page.bring_to_front()
    return page

def _check_auth_or_captcha(page):
    info = page.evaluate('''() => {{
        const url = location.href || '';
        const title = document.title || '';
        const hasChallenge = !!document.querySelector(
            'iframe[src*="recaptcha"], iframe[src*="hcaptcha"], iframe[src*="turnstile"], .cf-turnstile, .g-recaptcha, #captcha'
        );
        return {{ url, title, isLogin: url.includes('login.html'), hasChallenge }};
    }}''')
    if info["isLogin"] or info["hasChallenge"]:
        raise RuntimeError(
            f"AUTH_OR_CAPTCHA_BLOCKED: Temu session requires login or verification at {{info['url']}} (title={{info['title']!r}})."
        )

def _ensure_page(page, target_url, path_token):
    _check_auth_or_captcha(page)
    if path_token not in page.url or "no-auth.html" in page.url:
        page.goto(target_url, wait_until="domcontentloaded", timeout=30000)
        page.wait_for_timeout(1600)
        _check_auth_or_captcha(page)

def _get_header(page):
    h = page.evaluate('''() => {{
        const btn = document.querySelector('[class*="-xLAjgVe"]');
        const img = btn ? btn.querySelector('img') : null;
        const lang = btn ? btn.querySelector('[class*="LRYWV6pi"]') : null;
        const store = document.querySelector('[class*="1X16aH-J"]');
        return {{
            url: location.href,
            flagSrc: img ? img.src.split('?')[0] : '',
            uiLang: lang ? lang.innerText.trim() : '',
            store: store ? store.innerText.trim() : ''
        }};
    }}''')
    h["cc"] = FLAG_TO_CC.get(h["flagSrc"], "UNKNOWN")
    return h

def _open_country_portal(page):
    is_open = page.evaluate('''() => Array.from(document.querySelectorAll('[data-testid="beast-core-portal"] [class*="3SKUbd9S"]')).some(e => e.getBoundingClientRect().width > 10)''')
    if not is_open:
        page.locator('[class*="-xLAjgVe"]').click()
        page.wait_for_timeout(500)

def _close_country_portal(page):
    is_open = page.evaluate('''() => Array.from(document.querySelectorAll('[data-testid="beast-core-portal"] [class*="3SKUbd9S"]')).some(e => e.getBoundingClientRect().width > 10)''')
    if is_open:
        page.locator('[class*="-xLAjgVe"]').click()
        page.wait_for_timeout(300)

def _discover_active_markets_and_brands(page):
    _ensure_page(page, "https://seller-eu.temu.com/tax-document-library.html", "tax-document-library.html")
    # 1. Active markets
    _open_country_portal(page)
    active_labels = page.evaluate('''() => {{
        const portal = Array.from(document.querySelectorAll('[data-testid="beast-core-portal"]'))
            .find(el => el.getBoundingClientRect().width > 10 && el.querySelector('[class*="3SKUbd9S"]'));
        if (!portal) return [];
        const col = portal.querySelector('[class*="3SKUbd9S"] > div');
        let sec = '';
        const out = [];
        for (const ch of col.children) {{
            const t = (ch.innerText || '').trim();
            if (t.includes('active markets') || t.includes('Expand to')) sec = t;
            else if (sec.includes('active')) out.push(t);
        }}
        return out;
    }}''')
    _close_country_portal(page)
    countries = [MARKET_LABEL_TO_CC[lbl] for lbl in active_labels if lbl in MARKET_LABEL_TO_CC]

    # 2. Brands from Switch stores modal
    page.locator('[class*="1X16aH-J"]').click()
    page.wait_for_timeout(500)
    page.evaluate('''() => {{
        const sw = Array.from(document.querySelectorAll('[data-testid="beast-core-portal"] [role="button"]'))
            .find(b => (b.innerText || '').trim() === 'Switch');
        if (sw) sw.click();
    }}''')
    page.wait_for_timeout(650)
    brands = page.evaluate('''() => {{
        const cards = Array.from(document.querySelectorAll('[data-testid="beast-core-modal"] [role="button"]'));
        return cards
            .filter(c => !(c.innerText || '').includes('Add a new store'))
            .map(c => (c.innerText || '').trim().split('\\n')[0].trim())
            .filter(Boolean);
    }}''')
    if page.locator('[data-testid="beast-core-modal"] .giFsLzYy').count() > 0:
        page.locator('[data-testid="beast-core-modal"] .giFsLzYy').click()
        page.wait_for_timeout(400)
    return countries, brands

def _switch_country_and_brand(page, cc, brand, target_url, path_token):
    _ensure_page(page, target_url, path_token)
    cur = _get_header(page)
    # Country FIRST (switching country resets brand to Icinger Power)
    if cur["cc"] != cc:
        label = CC_TO_MARKET_LABEL[cc]
        _open_country_portal(page)
        page.locator('[data-testid="beast-core-portal"] [role="button"]', has_text=label).click()
        page.wait_for_load_state("domcontentloaded")
        page.wait_for_timeout(1800)
        _ensure_page(page, target_url, path_token)
        cur = _get_header(page)
    # Brand SECOND (preserves active country)
    if cur["store"] != brand:
        page.locator('[class*="1X16aH-J"]').click()
        page.wait_for_timeout(500)
        page.evaluate('''() => {{
            const sw = Array.from(document.querySelectorAll('[data-testid="beast-core-portal"] [role="button"]'))
                .find(b => (b.innerText || '').trim() === 'Switch');
            if (sw) sw.click();
        }}''')
        page.wait_for_timeout(650)
        clicked = page.evaluate('''(name) => {{
            const cards = Array.from(document.querySelectorAll('[data-testid="beast-core-modal"] [role="button"]'));
            const c = cards.find(el => (el.innerText || '').trim().split('\\n')[0].trim() === name);
            if (c) {{ c.click(); return true; }}
            return false;
        }}''', brand)
        if not clicked:
            raise RuntimeError(f"Brand {{brand!r}} not found in Switch stores modal.")
        page.wait_for_load_state("domcontentloaded")
        page.wait_for_timeout(2000)
        _ensure_page(page, target_url, path_token)
        cur = _get_header(page)
    if cur["cc"] != cc or cur["store"] != brand:
        raise RuntimeError(f"Header mismatch after switch: expected ({{cc}}, {{brand}}), got {{cur}}")
    return cur
"""


def discover_pairs(
    countries_filter: Optional[List[str]] = None,
    brands_filter: Optional[List[str]] = None,
) -> Tuple[List[str], List[str]]:
    code = _DAEMON_HELPERS + """
page = _get_temu_page()
countries, brands = _discover_active_markets_and_brands(page)
result = {"countries": countries, "brands": brands}
"""
    info = daemon_exec(code, timeout=60.0)
    countries = countries_filter if countries_filter else info["countries"]
    brands = brands_filter if brands_filter else info["brands"]
    return countries, brands


def scan_month_sales(
    year: int,
    month: int,
    pairs: List[Tuple[str, str]],
    output_dir: Path,
) -> List[Dict[str, Any]]:
    # Group pairs in country-first order to minimize switches
    ordered = sorted(pairs, key=lambda p: (p[0], 0 if p[1] == DEFAULT_BRAND else 1, p[1]))
    results: List[Dict[str, Any]] = []
    # Execute country-by-country so each daemon call stays well under the 180s socket limit
    by_cc: Dict[str, List[str]] = {}
    for cc, brand in ordered:
        by_cc.setdefault(cc, []).append(brand)

    for cc, brands in by_cc.items():
        code = _DAEMON_HELPERS + rf"""
page = _get_temu_page()
cc = {cc!r}
brands = {brands!r}
year = {year!r}
month = {month!r}

def _parse_metrics():
    return page.evaluate(r'''() => {{
        const txt = document.body.innerText;
        const mSales = txt.match(/Base price sales\n([^\n]+)/);
        const mOrders = txt.match(/Orders\n(\d+)/);
        const mRange = txt.match(/\((\d{{4}}-\d{{2}}-\d{{2}} ~ \d{{4}}-\d{{2}}-\d{{2}})\)/);
        return {{
            sales: mSales ? mSales[1].trim() : null,
            orders: mOrders ? parseInt(mOrders[1], 10) : null,
            range: mRange ? mRange[1] : null
        }};
    }}''')

def _select_analytics_month(yr, mo):
    page.locator('.xiqxwrCW >> visible=true').first.click()
    page.wait_for_timeout(350)
    page.locator('[data-testid="beast-core-portal"] li[role="option"]', has_text="By month").first.click()
    page.wait_for_timeout(350)
    mp = page.locator('input[data-testid="beast-core-monthPicker-htmlInput"] >> visible=true').first
    mp.click()
    page.wait_for_timeout(400)
    for _ in range(5):
        cur_yr = page.evaluate(r'''() => {{
            const portals = Array.from(document.querySelectorAll('[data-testid="beast-core-portal"]')).filter(p => p.getBoundingClientRect().width > 10);
            for (const p of portals) {{
                const inp = p.querySelector('input[data-testid="beast-core-select-htmlInput"]');
                if (inp && /^\d{{4}}$/.test(inp.value.trim())) return parseInt(inp.value.trim(), 10);
            }}
            return null;
        }}''')
        if cur_yr == yr or cur_yr is None:
            break
        if cur_yr > yr:
            page.locator('[data-testid="beast-core-portal"] [data-testid="beast-core-icon-left"] >> visible=true').first.click()
        else:
            page.locator('[data-testid="beast-core-portal"] [data-testid="beast-core-icon-right"] >> visible=true').first.click()
        page.wait_for_timeout(300)
    mon_candidates = [MONTH_PICKER_LABELS[mo].lower(), MONTH_ANALYTICS_LABELS[mo].lower()]
    page.evaluate('''(cands) => {{
        const portals = Array.from(document.querySelectorAll('[data-testid="beast-core-portal"]')).filter(p => p.getBoundingClientRect().width > 10);
        for (const p of portals) {{
            const cell = Array.from(p.querySelectorAll('td, div, span, button')).find(
                el => el.children.length === 0 && cands.includes((el.innerText || '').trim().toLowerCase())
            );
            if (cell) {{ cell.click(); return true; }}
        }}
        return false;
    }}''', mon_candidates)
    page.wait_for_timeout(350)
    page.locator('[role="button"]:has-text("Apply") >> visible=true').first.click()
    page.wait_for_timeout(1200)
    return _parse_metrics()

out = []
for brand in brands:
    _switch_country_and_brand(page, cc, brand, "https://seller-eu.temu.com/analytics-store.html", "analytics-store.html")
    m = _select_analytics_month(year, month)
    out.append({{"cc": cc, "brand": brand, "orders": m["orders"], "sales": m["sales"], "range": m["range"]}})
result = out
"""
        chunk = daemon_exec(code, timeout=120.0)
        for row in chunk:
            dst = target_csv_path(output_dir, row["cc"], row["brand"], year, month)
            row["target_path"] = str(dst)
            row["exists"] = dst.exists()
            results.append(row)
    return results


def request_reports(
    year: int,
    month: int,
    pairs: List[Tuple[str, str]],
    output_dir: Path,
    force: bool = False,
) -> List[Dict[str, Any]]:
    ordered = sorted(pairs, key=lambda p: (p[0], 0 if p[1] == DEFAULT_BRAND else 1, p[1]))
    by_cc: Dict[str, List[str]] = {}
    for cc, brand in ordered:
        dst = target_csv_path(output_dir, cc, brand, year, month)
        if dst.exists() and not force:
            continue
        by_cc.setdefault(cc, []).append(brand)

    results: List[Dict[str, Any]] = []
    for cc, brands in by_cc.items():
        code = _DAEMON_HELPERS + rf"""
page = _get_temu_page()
cc = {cc!r}
brands = {brands!r}
year = {year!r}
month = {month!r}
force = {force!r}
target_val = f"{{year:04d}}/{{month:02d}}"
range_needle = f"{{MONTH_RANGE_PREFIX[month]}} {{year}}"

def _pick_month(yr, mo):
    mp = page.locator('input[data-testid="beast-core-monthPicker-htmlInput"]').first
    if mp.input_value().strip() == f"{{yr:04d}}/{{mo:02d}}":
        return mp.input_value().strip()
    mp.click()
    page.wait_for_timeout(450)
    for _ in range(5):
        cur_yr = page.evaluate(r'''() => {{
            const root = document.querySelector('[data-testid="beast-core-monthPicker-dropdown-contentRoot"]');
            const inp = root ? root.querySelector('input[data-testid="beast-core-select-htmlInput"]') : null;
            return inp ? parseInt(inp.value, 10) : null;
        }}''')
        if cur_yr == yr or cur_yr is None:
            break
        if cur_yr > yr:
            page.locator('[data-testid="beast-core-monthPicker-dropdown-contentRoot"] [data-testid="beast-core-icon-left"]').click()
        else:
            page.locator('[data-testid="beast-core-monthPicker-dropdown-contentRoot"] [data-testid="beast-core-icon-right"]').click()
        page.wait_for_timeout(300)
    mlabel = MONTH_PICKER_LABELS[mo]
    page.evaluate(r'''(lbl) => {{
        const root = document.querySelector('[data-testid="beast-core-monthPicker-dropdown-contentRoot"]');
        const cell = Array.from(root.querySelectorAll('td, div, span, button'))
            .find(el => el.children.length === 0 && (el.innerText || '').trim().toLowerCase() === lbl.toLowerCase());
        if (cell) cell.click();
    }}''', mlabel)
    page.wait_for_timeout(400)
    return mp.input_value().strip()

out = []
for brand in brands:
    _switch_country_and_brand(page, cc, brand, "https://seller-eu.temu.com/tax-document-library.html", "tax-document-library.html")
    page.locator('[data-testid="beast-core-tab-itemLabel"]').nth(2).click()
    page.wait_for_timeout(1100)
    rows = page.evaluate(r'''() => Array.from(document.querySelectorAll('table tbody tr')).map(tr =>
        Array.from(tr.querySelectorAll('td')).map(td => td.innerText.trim().replace(/\s+/g, ' '))
    )''')
    existing_status = None
    for r in rows:
        if len(r) >= 5 and range_needle in r[1] and any(s in r[4] for s in ("Succeeded", "Processing")):
            existing_status = r[4]
            break
    if existing_status and not force:
        out.append({{"cc": cc, "brand": brand, "action": "already_exists", "status": existing_status}})
        continue
    picked = _pick_month(year, month)
    page.locator('[role="button"]', has_text="Request report").first.click()
    page.wait_for_timeout(1200)
    out.append({{"cc": cc, "brand": brand, "action": "requested", "picked": picked}})
result = out
"""
        results.extend(daemon_exec(code, timeout=120.0))
    return results


def download_reports(
    year: int,
    month: int,
    pairs: List[Tuple[str, str]],
    output_dir: Path,
    require_invoice: bool = False,
    force: bool = False,
) -> List[Dict[str, Any]]:
    ordered = sorted(pairs, key=lambda p: (p[0], 0 if p[1] == DEFAULT_BRAND else 1, p[1]))
    by_cc: Dict[str, List[str]] = {}
    skipped: List[Dict[str, Any]] = []
    for cc, brand in ordered:
        dst = target_csv_path(output_dir, cc, brand, year, month)
        if dst.exists() and not force:
            skipped.append({"cc": cc, "brand": brand, "status": "already_saved", "path": str(dst)})
            continue
        by_cc.setdefault(cc, []).append(brand)

    results: List[Dict[str, Any]] = list(skipped)
    tmp_dir = Path(tempfile.mkdtemp(prefix="temu_vat_dl_"))
    try:
        for cc, brands in by_cc.items():
            code = _DAEMON_HELPERS + rf"""
import os as _os
page = _get_temu_page()
cc = {cc!r}
brands = {brands!r}
year = {year!r}
month = {month!r}
tmp_dir = {str(tmp_dir)!r}
range_needle = f"{{MONTH_RANGE_PREFIX[month]}} {{year}}"

out = []
for brand in brands:
    _switch_country_and_brand(page, cc, brand, "https://seller-eu.temu.com/tax-document-library.html", "tax-document-library.html")
    page.locator('[data-testid="beast-core-tab-itemLabel"]').nth(2).click()
    page.wait_for_timeout(1100)
    rows = page.evaluate(r'''() => Array.from(document.querySelectorAll('table tbody tr')).map(tr =>
        Array.from(tr.querySelectorAll('td')).map(td => td.innerText.trim().replace(/\s+/g, ' '))
    )''')
    matched_idx = None
    matched_status = None
    for idx, r in enumerate(rows):
        if len(r) >= 6 and range_needle in r[1]:
            matched_status = r[4]
            if "Succeeded" in r[4] and "Download report" in r[5]:
                matched_idx = idx
                break
    if matched_idx is None:
        out.append({{"cc": cc, "brand": brand, "status": matched_status or "not_found", "tmp_path": None}})
        continue
    dl_btn = page.locator('table tbody tr').nth(matched_idx).locator('[role="button"], button, a', has_text="Download report").first
    with page.expect_download(timeout=20000) as dl_ctx:
        dl_btn.click()
    dl = dl_ctx.value
    tmp_path = _os.path.join(tmp_dir, f"{{cc}}-{{brand.replace(' ', '_')}}-{{year}}-{{month:02d}}.csv")
    dl.save_as(tmp_path)
    out.append({{"cc": cc, "brand": brand, "status": "downloaded_tmp", "suggested_filename": dl.suggested_filename, "tmp_path": tmp_path}})
result = out
"""
            chunk = daemon_exec(code, timeout=120.0)
            for item in chunk:
                tmp_path_str = item.pop("tmp_path", None)
                if not tmp_path_str:
                    results.append(item)
                    continue
                tmp_path = Path(tmp_path_str)
                stats = inspect_csv_file(tmp_path)
                item.update(stats)
                if stats["data_rows"] == 0:
                    item["status"] = "skipped_empty_csv"
                    results.append(item)
                    continue
                if require_invoice and stats["invoiced_rows"] == 0:
                    item["status"] = "skipped_no_invoiced_rows"
                    results.append(item)
                    continue
                dst = target_csv_path(output_dir, item["cc"], item["brand"], year, month)
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(tmp_path, dst)
                item["status"] = "saved"
                item["path"] = str(dst)
                results.append(item)
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)
    return results


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Download Temu EU VAT Transactions Reports via persistent Chrome CDP daemon.")
    sub = p.add_subparsers(dest="cmd", required=True)

    def add_common(sp: argparse.ArgumentParser) -> None:
        sp.add_argument("--month", required=True, type=parse_month_arg, help="Target month YYYY-MM (e.g. 2026-11)")
        sp.add_argument("--output-dir", type=Path, default=DEFAULT_OUTPUT_DIR, help="Root temu-vat-reports directory")
        sp.add_argument("--countries", type=str, default="", help="Comma-separated country codes (e.g. FR,DE,IT,ES)")
        sp.add_argument("--brands", type=str, default="", help="Comma-separated store names (e.g. 'Icinger Power,Musuly,Pradize')")
        sp.add_argument("--pairs", type=str, default="", help="Explicit comma-separated CC:Brand pairs (e.g. DE:Musuly,IT:Musuly)")

    sp_scan = sub.add_parser("scan", help="Scan monthly orders across active (country, brand) pairs via Store analytics.")
    add_common(sp_scan)

    sp_req = sub.add_parser("request", help="Request missing VAT reports for pairs with sales.")
    add_common(sp_req)
    sp_req.add_argument("--force", action="store_true", help="Request even if local CSV or active row already exists.")

    sp_dl = sub.add_parser("download", help="Download ready (Succeeded) VAT reports, validate non-empty rows, and save.")
    add_common(sp_dl)
    sp_dl.add_argument("--require-invoice", action="store_true", help="Skip CSVs with 0 invoiced rows (e.g. canceled-before-ship).")
    sp_dl.add_argument("--force", action="store_true", help="Overwrite existing local CSV files.")

    sp_sync = sub.add_parser("sync", help="Scan sales -> request missing reports -> wait -> download ready reports.")
    add_common(sp_sync)
    sp_sync.add_argument("--wait-secs", type=int, default=150, help="Seconds to wait for newly requested reports (default 150).")
    sp_sync.add_argument("--require-invoice", action="store_true", help="Skip CSVs with 0 invoiced rows.")
    sp_sync.add_argument("--force", action="store_true", help="Re-request and overwrite existing local CSV files.")
    return p


def resolve_pairs(args: argparse.Namespace) -> List[Tuple[str, str]]:
    if args.pairs:
        return parse_pairs_arg(args.pairs)
    c_filter = [c.strip().upper() for c in args.countries.split(",") if c.strip()] or None
    b_filter = [b.strip() for b in args.brands.split(",") if b.strip()] or None
    countries, brands = discover_pairs(c_filter, b_filter)
    return [(cc, b) for cc in countries for b in brands]


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    year, month = args.month

    try:
        pairs = resolve_pairs(args)

        if args.cmd == "scan":
            scanned = scan_month_sales(year, month, pairs, args.output_dir)
            print(json.dumps({"month": f"{year:04d}-{month:02d}", "results": scanned}, ensure_ascii=False, indent=2))
            return 0

        if args.cmd == "request":
            if args.pairs:
                active_pairs = pairs
                scanned = None
            else:
                scanned = scan_month_sales(year, month, pairs, args.output_dir)
                active_pairs = [(r["cc"], r["brand"]) for r in scanned if (r.get("orders") or 0) > 0]
            reqs = request_reports(year, month, active_pairs, args.output_dir, force=args.force)
            print(json.dumps({"month": f"{year:04d}-{month:02d}", "scanned": scanned, "requested": reqs}, ensure_ascii=False, indent=2))
            return 0

        if args.cmd == "download":
            dls = download_reports(
                year, month, pairs, args.output_dir,
                require_invoice=args.require_invoice,
                force=args.force,
            )
            print(json.dumps({"month": f"{year:04d}-{month:02d}", "downloaded": dls}, ensure_ascii=False, indent=2))
            return 0

        if args.cmd == "sync":
            scanned = scan_month_sales(year, month, pairs, args.output_dir) if not args.pairs else None
            active_pairs = (
                pairs if args.pairs
                else [(r["cc"], r["brand"]) for r in scanned if (r.get("orders") or 0) > 0]
            )
            reqs = request_reports(year, month, active_pairs, args.output_dir, force=args.force)
            need_wait = any(r.get("action") == "requested" or r.get("status") == "Processing" for r in reqs)
            dls: List[Dict[str, Any]] = []
            if active_pairs:
                if need_wait:
                    deadline = time.time() + max(30, args.wait_secs)
                    pending = list(active_pairs)
                    while pending:
                        sleep_s = min(30, max(5, int(deadline - time.time())))
                        if time.time() < deadline:
                            time.sleep(sleep_s)
                        batch = download_reports(
                            year, month, pending, args.output_dir,
                            require_invoice=args.require_invoice,
                            force=args.force,
                        )
                        still_processing: List[Tuple[str, str]] = []
                        for item in batch:
                            if item.get("status") == "Processing" and time.time() < deadline:
                                still_processing.append((item["cc"], item["brand"]))
                            else:
                                dls.append(item)
                        pending = still_processing
                else:
                    dls = download_reports(
                        year, month, active_pairs, args.output_dir,
                        require_invoice=args.require_invoice,
                        force=args.force,
                    )
            print(json.dumps({
                "month": f"{year:04d}-{month:02d}",
                "scanned": scanned,
                "requested": reqs,
                "downloaded": dls,
            }, ensure_ascii=False, indent=2))
            return 0

    except AuthOrCaptchaBlockedError as ex:
        print(str(ex), file=sys.stderr)
        return 42

    return 0


if __name__ == "__main__":
    sys.exit(main())
