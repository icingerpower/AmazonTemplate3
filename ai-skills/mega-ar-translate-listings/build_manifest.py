#!/usr/bin/env python3
"""
Catalog eligibility & manifest builder for Amazon.ae and Amazon.sa rollout.

Applies the confirmed selection rules:
  - Burkini & Muslim Women Dresses: >= 3 sales in the last 12 months (parent-family level)
  - Muslim Men Dresses & Heels/Shoes/Boots:
        (created < 2 years ago) OR (sales in the last 3 years > 0)
  - Merges SP-API 12m/24m sales (`sales_v2.json`) with any local Seller Central
    CSV/TSV order exports (`--orders-csv`) to cover months 25-36 beyond SP-API's
    24-month retention window.
"""

from __future__ import annotations

import argparse
import collections
import csv
import json
import os
import re
import sys
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Tuple

DEFAULT_STORE_JSON = Path("/home/cedric/Dropbox/freelancers/projects/workingDirectory/amazonTemplate3/stores/A1PA6795UKMFR9.json")
DEFAULT_SALES_JSON = Path("/home/cedric/Dropbox/freelancers/projects/workingDirectory/amazonTemplate3/stores/sales_v2.json")

SHOE_CATEGORIES = {
    "shoes", "shoe", "sandal", "boot", "ankle boots", "thigh boots",
    "mary jane sneakers", "slipper", "sneaker",
}


def spu_root(sku: str) -> str:
    s = (sku or "").strip()
    m = re.match(r"^(?:P-)?(?:CAFTAN-|BURKINI-|ABAYA-|DJELLA-)?(CJ[A-Z]{2,6}\d{5,7})", s, re.I)
    if m:
        return m.group(1).upper()
    return s.split("-")[0].upper()


def classify_item(item: Dict[str, Any]) -> str:
    brand = (item.get("brand") or "").strip().lower()
    cat = (item.get("category") or "").strip().lower()
    gender = (item.get("gender") or "").strip().lower()
    title = (item.get("title") or "").strip().lower()
    sku = (item.get("sku") or "").strip().lower()

    if cat == "rug" or "carpet" in sku or "prayer mat" in title or "prayer rug" in title:
        return "OTHER"
    if cat in SHOE_CATEGORIES:
        return "SHOES_HEELS_BOOTS"

    is_kids = any(w in title for w in ("für kinder", "for kids", "for boys", "for girls", "enfant", "child"))
    is_women = (gender == "female") or any(w in title for w in ("women", "woman", "damen", "frauen", "femme", "mujer", "donna"))
    is_men = (gender == "male") or any(w in title for w in ("men's", "for men", "herren", "homme", "hombre", "uomo", "qamis", "thobe", "jubba", "kandura"))

    if brand == "musuly":
        if cat == "swimwear" or "burkini" in title or "burkini" in sku:
            return "BURKINI"
        if is_kids:
            return "MUSLIM_KIDS"
        if is_men and not is_women:
            return "MUSLIM_MEN_DRESS"
        return "MUSLIM_WOMEN_DRESS"

    if "burkini" in title or "burkini" in sku:
        return "BURKINI"
    if any(k in title or k in sku for k in ("abaya", "qamis", "thobe", "djellaba", "muslim dress", "islamic")):
        if is_men and not is_women:
            return "MUSLIM_MEN_DRESS"
        return "MUSLIM_WOMEN_DRESS"
    return "OTHER"


def _normalize_date_iso(raw: str) -> str:
    """Normalize YYYY-MM-DD..., MM/DD/YYYY, or DD/MM/YYYY to YYYY-MM-DD."""
    s = (raw or "").strip()
    if not s:
        return ""
    m_iso = re.match(r"^(\d{4})-(\d{2})-(\d{2})", s)
    if m_iso:
        return f"{m_iso.group(1)}-{m_iso.group(2)}-{m_iso.group(3)}"
    m_sl = re.match(r"^(\d{1,2})/(\d{1,2})/(\d{4})", s)
    if m_sl:
        a, b, yr = int(m_sl.group(1)), int(m_sl.group(2)), int(m_sl.group(3))
        # Amazon Economics uses MM/DD/YYYY (a<=12); EU CSVs may use DD/MM/YYYY (a>12)
        month, day = (a, b) if a <= 12 else (b, a)
        return f"{yr:04d}-{month:02d}-{day:02d}"
    return ""


def parse_local_orders_csvs(
    paths: Iterable[Path],
    cutoff_3y_iso: str,
    cutoff_12m_iso: str,
) -> Tuple[collections.Counter, collections.Counter, collections.Counter, collections.Counter]:
    """
    Parse one or more Seller Central order CSV/TSV files (recursive if directory).
    Auto-detects comma vs tab delimiter and standard Amazon column names.
    Excludes canceled orders and non-Amazon MCF orders when channel is present.

    Returns (asin_sales_3y, sku_sales_3y, asin_sales_12m, sku_sales_12m).
    """
    asin_3y: collections.Counter = collections.Counter()
    sku_3y: collections.Counter = collections.Counter()
    asin_12m: collections.Counter = collections.Counter()
    sku_12m: collections.Counter = collections.Counter()

    files: List[Path] = []
    for p in paths:
        if p.is_dir():
            for root, _, fns in os.walk(p):
                for fn in sorted(fns):
                    if fn.lower().endswith((".csv", ".tsv", ".txt")):
                        files.append(Path(root) / fn)
        elif p.is_file():
            files.append(p)

    seen_order_items = set()

    for fp in files:
        try:
            raw = fp.read_text(encoding="utf-8-sig", errors="replace")
        except Exception:
            continue
        first_line = raw.splitlines()[0] if raw else ""
        delim = "\t" if first_line.count("\t") > first_line.count(",") else ","
        reader = csv.DictReader(raw.splitlines(), delimiter=delim)
        if not reader.fieldnames:
            continue
        fmap = {f.strip().lower(): f for f in reader.fieldnames if f}

        def get_col(row: dict, *cands: str) -> str:
            for c in cands:
                real = fmap.get(c)
                if real and row.get(real) is not None:
                    return str(row[real]).strip()
            return ""

        for row in reader:
            status = get_col(row, "order-status", "item-status", "status").lower()
            if "cancel" in status:
                continue
            channel = get_col(row, "sales-channel", "sales channel").lower()
            if channel and "non-amazon" in channel:
                continue

            date_raw = get_col(row, "purchase-date", "purchase date", "order-date", "start date", "date")
            date_iso = _normalize_date_iso(date_raw)
            if date_iso and date_iso < cutoff_3y_iso:
                continue

            asin = get_col(row, "asin")
            sku = get_col(row, "sku", "seller-sku", "merchant-sku", "merchant sku", "msku")
            if not asin and not sku:
                continue

            qty_raw = get_col(row, "quantity", "quantity-purchased", "dispatched quantity", "units sold", "units", "units ordered") or "1"
            try:
                qty = int(float(qty_raw))
            except ValueError:
                qty = 1
            if qty <= 0:
                continue

            order_id = get_col(row, "amazon-order-id", "amazon order id", "order-id", "order id")
            item_id = get_col(row, "order-item-id", "amazon order item id", "shipment item id")
            if order_id:
                dedup_key = (order_id, item_id or sku or asin)
                if dedup_key in seen_order_items:
                    continue
                seen_order_items.add(dedup_key)

            if asin:
                asin_3y[asin] += qty
                if not date_iso or date_iso >= cutoff_12m_iso:
                    asin_12m[asin] += qty
            if sku:
                sku_3y[sku.lower()] += qty
                if not date_iso or date_iso >= cutoff_12m_iso:
                    sku_12m[sku.lower()] += qty

    return asin_3y, sku_3y, asin_12m, sku_12m


def evaluate_family_eligibility(
    bucket: str,
    earliest_or_newest_created: str,
    sales_12m: int,
    sales_3y: int,
    cutoff_2y_iso: str,
    include_kids: bool = False,
) -> Tuple[bool, str]:
    """Pure eligibility predicate matching confirmed business rules."""
    if bucket == "OTHER":
        return False, "out_of_scope_category"
    if bucket == "MUSLIM_KIDS" and not include_kids:
        return False, "kids_excluded"

    if bucket in ("BURKINI", "MUSLIM_WOMEN_DRESS", "MUSLIM_KIDS"):
        if sales_12m >= 3:
            return True, f"sales_12m={sales_12m}>=3"
        return False, f"sales_12m={sales_12m}<3"

    # MUSLIM_MEN_DRESS & SHOES_HEELS_BOOTS: (<2 years old) OR (sales in last 3 years > 0)
    is_recent = bool(earliest_or_newest_created and earliest_or_newest_created >= cutoff_2y_iso)
    if is_recent:
        return True, f"created={earliest_or_newest_created}>={cutoff_2y_iso}"
    if sales_3y > 0:
        return True, f"sales_3y={sales_3y}>0"
    return False, f"old({earliest_or_newest_created or '?'})_and_zero_3y_sales"


def main() -> int:
    ap = argparse.ArgumentParser(description="Build filtered MENA rollout manifest with 2y/3y + local CSV sales rules.")
    ap.add_argument("--store-json", default=str(DEFAULT_STORE_JSON))
    ap.add_argument("--sales-json", default=str(DEFAULT_SALES_JSON))
    ap.add_argument("--orders-csv", action="append", default=[], help="Local CSV/TSV file or directory of historical orders (repeatable)")
    ap.add_argument("--include-kids", action="store_true", help="Include qualifying kids' Muslim djellabas (>=3 sales)")
    ap.add_argument("--out", required=True, help="Output JSON manifest path (also writes .csv alongside)")
    args = ap.parse_args()

    now = datetime.now(timezone.utc)
    cutoff_2y = (now - timedelta(days=730)).strftime("%Y-%m-%d")
    cutoff_3y = (now - timedelta(days=1095)).strftime("%Y-%m-%d")
    cutoff_12m = (now - timedelta(days=365)).strftime("%Y-%m-%d")

    store = json.loads(Path(args.store_json).read_text(encoding="utf-8"))
    live = [x for x in store if not x.get("deleted")]

    sales_data = json.loads(Path(args.sales_json).read_text(encoding="utf-8"))
    spapi_asin_12m: collections.Counter = collections.Counter()
    for sv in (sales_data.get("slices") or {}).values():
        for asin, qty in sv.items():
            spapi_asin_12m[asin] += int(qty)

    csv_asin_3y, csv_sku_3y, csv_asin_12m, csv_sku_12m = parse_local_orders_csvs(
        [Path(p) for p in args.orders_csv], cutoff_3y, cutoff_12m
    )

    by_bucket_model: Dict[Tuple[str, str], List[dict]] = collections.defaultdict(list)
    for item in live:
        b = classify_item(item)
        if b == "OTHER":
            continue
        by_bucket_model[(b, spu_root(item.get("sku", "")))].append(item)

    kept: List[Dict[str, Any]] = []
    skipped: List[Dict[str, Any]] = []

    for (bucket, model_id), items in sorted(by_bucket_model.items()):
        dates = [x.get("createdDate") or "" for x in items if x.get("createdDate")]
        newest_date = max(dates) if dates else ""
        # Combine SP-API 12m with local CSV (avoiding double count by taking max per ASIN on 12m, and adding older CSV)
        s12 = sum(max(spapi_asin_12m[x["asin"]], csv_asin_12m[x["asin"]], csv_sku_12m[(x.get("sku") or "").lower()]) for x in items)
        s3y = sum(max(spapi_asin_12m[x["asin"]], csv_asin_3y[x["asin"]], csv_sku_3y[(x.get("sku") or "").lower()]) for x in items)

        ok, reason = evaluate_family_eligibility(bucket, newest_date, s12, s3y, cutoff_2y, include_kids=args.include_kids)
        rec = {
            "bucket": bucket,
            "model_id": model_id,
            "brand": items[0].get("brand", ""),
            "categories": sorted({x.get("category", "") for x in items}),
            "child_count": len(items),
            "newest_created": newest_date,
            "sales_12m": s12,
            "sales_3y": s3y,
            "eligible": ok,
            "reason": reason,
            "seed_sku": items[0].get("sku", ""),
            "sample_title": items[0].get("title", "")[:80],
        }
        (kept if ok else skipped).append(rec)

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(
        json.dumps(
            {
                "generated_utc": now.strftime("%Y-%m-%dT%H:%M:%SZ"),
                "cutoffs": {"2y": cutoff_2y, "3y": cutoff_3y, "12m": cutoff_12m},
                "orders_csv_sources": args.orders_csv,
                "kept_models": len(kept),
                "kept_asins": sum(r["child_count"] for r in kept),
                "skipped_models": len(skipped),
                "skipped_asins": sum(r["child_count"] for r in skipped),
                "kept": kept,
                "skipped": skipped,
            },
            ensure_ascii=False,
            indent=2,
        ),
        encoding="utf-8",
    )

    csv_path = out_path.with_suffix(".csv")
    with csv_path.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(
            f,
            fieldnames=["eligible", "bucket", "model_id", "brand", "child_count", "newest_created", "sales_12m", "sales_3y", "reason", "seed_sku", "sample_title"],
        )
        w.writeheader()
        for r in kept + skipped:
            row = {k: r[k] for k in w.fieldnames}
            w.writerow(row)

    print(f"Manifest saved: {out_path} and {csv_path}")
    print(f"  KEPT:    {len(kept)} models ({sum(r['child_count'] for r in kept)} ASINs)")
    print(f"  SKIPPED: {len(skipped)} models ({sum(r['child_count'] for r in skipped)} ASINs)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
