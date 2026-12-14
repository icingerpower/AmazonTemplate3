#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Parse Amazon Seller Central downloaded *-processing-summary.xlsm files into
structured counts and categorized error/warning buckets:
  - expected_gpsr: GPSR compliance codes (100632, 100527, 100528)
  - expected_ignored_attr: deprecated flat-file attribute warnings (90000900)
  - image_errors: missing/invalid main image (18320) or HTTP 404 image URLs (300404)
  - variation_errors: parent/child or duplicate variation errors (8007, 8016, 8801, 8802, 8803, 99001, etc.)
  - other_errors: any remaining ERROR-severity rows
  - other_warnings: any remaining WARNING/INFO rows
"""

from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any, Dict, List

import openpyxl

GPSR_CODES = {"100632", "100527", "100528"}
REVIEW_PENDING_CODES = {"100521"}  # Standard 48h compliance review (e.g., DE)
IGNORED_ATTR_CODES = {"90000900"}
IMAGE_ERROR_CODES = {"18320", "300404", "20000", "20004", "20005", "20008", "20009"}
VARIATION_ERROR_CODES = {"8007", "8016", "8026", "8801", "8802", "8803", "8804", "8805"}

ERROR_CATEGORY_MARKERS = ("error", "erreur", "errore", "fehler", "fout", "błąd", "fel", "hata", "خطأ", "エラー")


def _is_error_category(cat: str) -> bool:
    c = (cat or "").strip().lower()
    return any(m in c for m in ERROR_CATEGORY_MARKERS)


def parse_processing_summary(summary_path: str | Path) -> Dict[str, Any]:
    p = Path(summary_path)
    wb = openpyxl.load_workbook(p, read_only=True, data_only=True)
    try:
        # Feed Processing Summary is consistently sheet index 1
        ws = wb[wb.sheetnames[1]]
        rows = list(ws.iter_rows(min_row=1, max_row=300, values_only=True))

        summary_metrics: List[Dict[str, Any]] = []
        issue_rows: List[Dict[str, Any]] = []

        in_table = False
        col_offset = 0
        for r in rows:
            vals = [str(x).strip() if x is not None else "" for x in r[:10]]
            non_empty = [v for v in vals if v]
            if not non_empty:
                continue

            # Detect error table header row: "#" may be in col 0 or col 1
            if "#" in vals[:3]:
                in_table = True
                col_offset = vals.index("#")
                continue

            if not in_table:
                if len(non_empty) == 2 and non_empty[1].replace(",", "").replace(".", "").isdigit():
                    summary_metrics.append({"label": non_empty[0], "value": int(non_empty[1].replace(",", ""))})
            else:
                sliced = vals[col_offset:]
                if not sliced or not sliced[0].isdigit():
                    # Stop at the end of the first grouped summary table (don't duplicate the secondary per-SKU table below)
                    if issue_rows:
                        break
                    continue
                code = sliced[1] if len(sliced) > 1 else ""
                category = sliced[2] if len(sliced) > 2 else ""
                store = sliced[3] if len(sliced) > 3 else ""
                message = sliced[4] if len(sliced) > 4 else ""
                field = sliced[5] if len(sliced) > 5 else ""
                count_str = sliced[6] if len(sliced) > 6 else ""
                count = int(count_str) if count_str.isdigit() else None
                issue_rows.append({
                    "index": int(sliced[0]),
                    "code": code,
                    "category": category,
                    "store": store,
                    "message": message,
                    "field": field,
                    "count": count,
                })

        buckets: Dict[str, List[Dict[str, Any]]] = {
            "expected_gpsr": [],
            "expected_review_pending": [],
            "expected_ignored_attr": [],
            "image_errors": [],
            "variation_errors": [],
            "other_errors": [],
            "other_warnings": [],
        }

        for item in issue_rows:
            code = item["code"]
            if code in GPSR_CODES:
                buckets["expected_gpsr"].append(item)
            elif code in REVIEW_PENDING_CODES:
                buckets["expected_review_pending"].append(item)
            elif code in IGNORED_ATTR_CODES:
                buckets["expected_ignored_attr"].append(item)
            elif code in IMAGE_ERROR_CODES:
                buckets["image_errors"].append(item)
            elif code in VARIATION_ERROR_CODES:
                buckets["variation_errors"].append(item)
            elif _is_error_category(item["category"]):
                buckets["other_errors"].append(item)
            else:
                buckets["other_warnings"].append(item)

        return {
            "file": str(p),
            "sheet": ws.title,
            "metrics": summary_metrics,
            "total_issue_groups": len(issue_rows),
            "buckets": buckets,
        }
    finally:
        wb.close()


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: processing_summary_parser.py <summary.xlsm>", file=sys.stderr)
        sys.exit(1)
    print(json.dumps(parse_processing_summary(sys.argv[1]), ensure_ascii=False, indent=2))
