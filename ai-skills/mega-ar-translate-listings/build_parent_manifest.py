#!/usr/bin/env python3
"""
Build a Parent-SKU-level MENA publishing manifest merging:
  1. All qualifying Musuly & Pradize families from mena_manifest_with_local_csv.json
  2. Every distinct Amazon Parent SKU (P-...) from Pradize shoe/boot template folders:
       71, 79, 81, 82, 83, 85, 86, 87, 88, 90, 91, 95, 96, 97
     (explicitly EXCLUDING 74, 75, 94, and non-shoe folders 80, 84, 89, 92, 93).

Why Parent-SKU-level?
  A single CJ prefix (e.g. CJNS2734151) often spans 2-5 separate Amazon Parent SKUs
  (different colors, heel heights, or shaft heights). Grouping by Parent SKU ensures
  EVERY variation family (including US-only folders 95/96/97) is extracted & published.
"""

from __future__ import annotations

import json
import re
from collections import Counter
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Set

import openpyxl

TPL_ROOT = Path("/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates")
WORK_ROOT = Path("/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai")
BASE_MANIFEST = WORK_ROOT / "mena_manifest_with_local_csv.json"
OUT_MANIFEST = WORK_ROOT / "mena_manifest_parent_level.json"

# User-confirmed shoe/heel/boot template folders: 71, 79-91 (shoes only), 95-97 (NO 74, 75, 94)
INCLUDED_SHOE_FOLDER_NUMS = {71, 79, 81, 82, 83, 85, 86, 87, 88, 90, 91, 95, 96, 97}
EXCLUDED_SHOE_FOLDER_NUMS = {74, 75, 94}
TEMPLATE_SHEET_NAMES = {"template", "modèle", "vorlage", "modello", "plantilla", "sjabloon", "mall", "szablon"}


def _pick_representative_templates(folder: Path) -> List[Path]:
    files = [
        f for f in sorted(folder.rglob("*.xls*"))
        if not f.name.startswith(("~$", ".~lock"))
        and "GS1" not in f.name
        and "Report" not in f.name
    ]
    pref = [f for f in files if "FILLED" in f.name.upper()] or files
    # Pick distinct marketplace templates (FR, COM, DE, UK, BE, ES, IT, JP, CA) so we capture all parents
    picked: List[Path] = []
    seen_tags: Set[str] = set()
    for f in pref:
        up = f.name.upper()
        tag = next((t for t in ("-FR", "-COM", "-DE", "-UK", "-BE", "-ES", "-IT", "-JP", "-CA") if t in up), "OTHER")
        if tag not in seen_tags or len(picked) < 3:
            picked.append(f)
            seen_tags.add(tag)
        if len(picked) >= 8:
            break
    return picked


def scan_shoe_template_parents(folder_nums: Set[int]) -> Dict[str, Dict[str, Any]]:
    parents: Dict[str, Dict[str, Any]] = {}
    for d in sorted(TPL_ROOT.iterdir()):
        if not d.is_dir():
            continue
        m = re.match(r"^(\d+)", d.name)
        if not m or int(m.group(1)) not in folder_nums:
            continue
        f_num = int(m.group(1))
        f_parents: Set[str] = set()
        for f in _pick_representative_templates(d):
            try:
                wb = openpyxl.load_workbook(f, read_only=True, data_only=True)
                for sname in wb.sheetnames:
                    if sname.lower() not in TEMPLATE_SHEET_NAMES:
                        continue
                    ws = wb[sname]
                    sku_col = parent_col = rel_col = None
                    for r_idx, row in enumerate(ws.iter_rows(values_only=True)):
                        if r_idx < 6:
                            for c_idx, val in enumerate(row):
                                sv = str(val or "").strip().lower()
                                if sv in ("item_sku", "contribution_sku#1.value", "seller-sku"):
                                    sku_col = c_idx
                                elif sv == "parent_sku" or ("parent_sku" in sv and "relationship" in sv):
                                    parent_col = c_idx
                                elif sv == "parent_child" or "parentage_level" in sv:
                                    rel_col = c_idx
                        elif sku_col is not None and r_idx >= 3:
                            sku = str(row[sku_col] or "").strip() if sku_col < len(row) else ""
                            if not sku or sku.lower().startswith(("item_sku", "contribution_sku", "example", "seller")):
                                continue
                            psku = (
                                str(row[parent_col] or "").strip()
                                if (parent_col is not None and parent_col < len(row) and row[parent_col])
                                else ""
                            )
                            is_p = sku.startswith("P-") or (
                                rel_col is not None
                                and rel_col < len(row)
                                and str(row[rel_col] or "").strip().lower() == "parent"
                            )
                            if is_p:
                                f_parents.add(sku)
                                rec = parents.setdefault(
                                    sku,
                                    {
                                        "parent_sku": sku,
                                        "folder": d.name,
                                        "folder_num": f_num,
                                        "children": [],
                                        "_cset": set(),
                                    },
                                )
                            elif psku:
                                f_parents.add(psku)
                                rec = parents.setdefault(
                                    psku,
                                    {
                                        "parent_sku": psku,
                                        "folder": d.name,
                                        "folder_num": f_num,
                                        "children": [],
                                        "_cset": set(),
                                    },
                                )
                                if sku not in rec["_cset"]:
                                    rec["_cset"].add(sku)
                                    rec["children"].append(sku)
                    break
                wb.close()
            except Exception as e:
                print(f"  [WARN] {d.name}/{f.name}: {e}")
        print(f"  Scanned {d.name:36s}: {len(f_parents):3d} parents")
    return parents


def _extract_cj_prefix(text: str) -> str:
    m = re.search(r"([A-Z]{2,6}\d{5,9})", text or "")
    return m.group(1) if m else ""


def main() -> int:
    base = json.loads(BASE_MANIFEST.read_text(encoding="utf-8"))
    base_kept: List[dict] = base.get("kept") or []

    # Lookup sales stats by CJ prefix from base manifest so template parents keep sales priority!
    sales_by_prefix: Dict[str, dict] = {}
    for item in base_kept:
        mid = item["model_id"]
        sales_by_prefix[mid] = item
        pfx = _extract_cj_prefix(item.get("seed_sku", ""))
        if pfx and pfx not in sales_by_prefix:
            sales_by_prefix[pfx] = item

    print("=== Scanning Pradize shoe/boot template folders (71, 79-91, 95-97) ===")
    tpl_parents = scan_shoe_template_parents(INCLUDED_SHOE_FOLDER_NUMS)
    print("=== Scanning EXCLUDED shoe template folders (74, 75, 94) ===")
    excl_parents = scan_shoe_template_parents(EXCLUDED_SHOE_FOLDER_NUMS)
    excl_skus: Set[str] = set()
    excl_prefixes: Set[str] = set()
    for psku, info in excl_parents.items():
        excl_skus.add(psku)
        excl_skus.update(info["children"])
        pfx = _extract_cj_prefix(psku)
        if pfx:
            excl_prefixes.add(pfx)
        for c in info["children"]:
            cp = _extract_cj_prefix(c)
            if cp:
                excl_prefixes.add(cp)
    # Never exclude a prefix that ALSO appears in an included folder
    incl_prefixes = {_extract_cj_prefix(p) for p in tpl_parents} | {
        _extract_cj_prefix(c) for info in tpl_parents.values() for c in info["children"]
    }
    excl_only_prefixes = excl_prefixes - incl_prefixes - {""}

    merged_kept: List[dict] = []
    seen_model_ids: Set[str] = set()
    excluded_from_base = 0

    # 1. Keep ALL existing base manifest items first (except any belonging exclusively to excluded 74/75/94!)
    for item in base_kept:
        mid = item["model_id"]
        seed = item.get("seed_sku", "")
        if item.get("bucket") == "SHOES_HEELS_BOOTS" and (seed in excl_skus or mid in excl_only_prefixes):
            excluded_from_base += 1
            continue
        merged_kept.append(item)
        seen_model_ids.add(mid)

    # 2. Add every distinct Parent SKU from template folders 71, 79-91, 95-97!
    #    Note: run_batch.py skips any entry whose seed_sku/parent_sku is already in uploaded_skus or existing_mena_catalog,
    #    so if a base manifest model_id already uploaded Parent A of CJNS2734151, Parent A will auto-skip while
    #    Parent B & Parent C of CJNS2734151 will be extracted & uploaded cleanly!
    added_tpl = 0
    skipped_no_child = 0
    for psku, info in sorted(tpl_parents.items()):
        children = info["children"]
        if not children:
            skipped_no_child += 1
            continue
        # Pick a clean mid-range child SKU (EU 38/39/40 if available) as seed_sku
        seed = next((c for c in children if any(sz in c for sz in ("-38", "-39", "-40", "04DW", "05EV"))), children[0])
        pfx = _extract_cj_prefix(psku) or _extract_cj_prefix(seed)
        ref = sales_by_prefix.get(pfx) or {}
        # Use Parent SKU as unique model_id (prefixed if needed so it never collides with CJ base model_id)
        mid = psku if psku not in seen_model_ids else f"TPL-{psku}"
        seen_model_ids.add(mid)
        merged_kept.append({
            "bucket": "SHOES_HEELS_BOOTS",
            "model_id": mid,
            "parent_sku": psku,
            "brand": "Pradize",
            "categories": ["SHOES"],
            "child_count": len(children),
            "newest_created": ref.get("newest_created", "2025-06-01"),
            "sales_12m": int(ref.get("sales_12m", 0)),
            "sales_3y": int(ref.get("sales_3y", 0)),
            "eligible": True,
            "reason": f"template_parent:{info['folder']}",
            "seed_sku": seed,
            "sample_skus": children[:5],
            "source_folder": info["folder"],
            "sample_title": ref.get("sample_title", psku),
        })
        added_tpl += 1

    out = {
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "source_base_manifest": str(BASE_MANIFEST),
        "included_shoe_folders": sorted(INCLUDED_SHOE_FOLDER_NUMS),
        "excluded_shoe_folders": [74, 75, 94],
        "counts": {
            "base_kept": len(base_kept),
            "excluded_from_base_74_75_94": excluded_from_base,
            "template_parents_added": added_tpl,
            "template_parents_skipped_no_child": skipped_no_child,
            "total_entries": len(merged_kept),
            "by_bucket": dict(Counter(x["bucket"] for x in merged_kept)),
        },
        "kept": merged_kept,
    }
    OUT_MANIFEST.write_text(json.dumps(out, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"\nSaved {OUT_MANIFEST}")
    print(json.dumps(out["counts"], indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
