#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Parse Amazon Seller Central *FILLEDNEW*.xlsm templates to extract:
  - authoritative primaryMarketplaceId and contentLanguageTag from Row 1 A1 `settings=`
  - Seller Central regional domain and account-switcher country label
  - parent variation families, child SKUs, colors, sizes, and main image URLs
"""

from __future__ import annotations

import glob
import json
import os
import sys
import urllib.parse
from dataclasses import dataclass, asdict
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import openpyxl


@dataclass(frozen=True)
class MarketplaceTarget:
    marketplace_id: str
    country_code: str
    country_name: str      # Exact label on /account-switcher/default/merchantMarketplace
    sc_domain: str         # Regional Seller Central host
    region: str            # EU | NA | JP | ME


# Keyed by Amazon Marketplace ID (without the "amzn1.mp.o." prefix)
MARKETPLACE_BY_ID: Dict[str, MarketplaceTarget] = {
    # Europe (unified EU Seller Central on sellercentral.amazon.co.uk)
    "A1F83G8C2ARO7P": MarketplaceTarget("A1F83G8C2ARO7P", "UK", "United Kingdom", "sellercentral.amazon.co.uk", "EU"),
    "A1PA6795UKMFR9": MarketplaceTarget("A1PA6795UKMFR9", "DE", "Germany",        "sellercentral.amazon.co.uk", "EU"),
    "A13V1IB3VIYZZH": MarketplaceTarget("A13V1IB3VIYZZH", "FR", "France",         "sellercentral.amazon.co.uk", "EU"),
    "A1RKKUPIHCS9HS": MarketplaceTarget("A1RKKUPIHCS9HS", "ES", "Spain",          "sellercentral.amazon.co.uk", "EU"),
    "APJ6JRA9NG5V4":  MarketplaceTarget("APJ6JRA9NG5V4",  "IT", "Italy",          "sellercentral.amazon.co.uk", "EU"),
    "A1805IZSGTT6HS": MarketplaceTarget("A1805IZSGTT6HS", "NL", "Netherlands",    "sellercentral.amazon.co.uk", "EU"),
    "A2NODRKZP88ZB9": MarketplaceTarget("A2NODRKZP88ZB9", "SE", "Sweden",         "sellercentral.amazon.co.uk", "EU"),
    "A1C3SOZRARQ6R3": MarketplaceTarget("A1C3SOZRARQ6R3", "PL", "Poland",         "sellercentral.amazon.co.uk", "EU"),
    "AMEN7PMS3EDWL":  MarketplaceTarget("AMEN7PMS3EDWL",  "BE", "Belgium",        "sellercentral.amazon.co.uk", "EU"),
    "A28R8C7NBKEWEA": MarketplaceTarget("A28R8C7NBKEWEA", "IE", "Ireland",        "sellercentral.amazon.co.uk", "EU"),
    "A33AVAJ2PDY3EV": MarketplaceTarget("A33AVAJ2PDY3EV", "TR", "Turkey",         "sellercentral.amazon.co.uk", "EU"),
    # North America
    "ATVPDKIKX0DER":  MarketplaceTarget("ATVPDKIKX0DER",  "US", "United States",  "sellercentral.amazon.com",   "NA"),
    "A2EUQ1WTGCTBG2": MarketplaceTarget("A2EUQ1WTGCTBG2", "CA", "Canada",         "sellercentral.amazon.com",   "NA"),
    "A1AM78C64UM0Y8": MarketplaceTarget("A1AM78C64UM0Y8", "MX", "Mexico",         "sellercentral.amazon.com",   "NA"),
    # Japan
    "A1VC38T7YXB528": MarketplaceTarget("A1VC38T7YXB528", "JP", "Japan",          "sellercentral.amazon.co.jp", "JP"),
    # Middle East
    "A2VIGQ35RCS4UG": MarketplaceTarget("A2VIGQ35RCS4UG", "AE", "United Arab Emirates", "sellercentral.amazon.ae", "ME"),
    "A17E79C6D8DWNP": MarketplaceTarget("A17E79C6D8DWNP", "SA", "Saudi Arabia",         "sellercentral.amazon.sa", "ME"),
}


def discover_fillednew_templates(folder: str | Path) -> List[Path]:
    """Return sorted *FILLEDNEW*.xlsm/.xlsx files in folder, excluding summaries & locks."""
    folder_p = Path(folder)
    out: List[Path] = []
    for ext in ("*.xlsm", "*.xlsx"):
        for p in sorted(folder_p.glob(ext)):
            name = p.name
            if name.startswith(".~lock.") or name.startswith("~$"):
                continue
            if "FILLEDNEW" not in name:
                continue
            if "processing-summary" in name.lower():
                continue
            out.append(p)
    return sorted(out)


def summary_path_for(template_path: str | Path) -> Path:
    """Standard path for the downloaded Processing Summary alongside the template."""
    p = Path(template_path)
    return p.with_name(f"{p.stem}-processing-summary{p.suffix}")


def _find_col(headers: List[str], substrings: Tuple[str, ...]) -> Optional[int]:
    for sub in substrings:
        for i, h in enumerate(headers):
            if sub in h:
                return i
    return None


def parse_template(template_path: str | Path) -> Dict:
    """Extract marketplace metadata and full parent/child family inventory from a FILLEDNEW workbook."""
    p = Path(template_path)
    wb = openpyxl.load_workbook(p, read_only=True, data_only=True)
    try:
        settings_str = ""
        template_sheet_name = None
        for name in wb.sheetnames:
            ws = wb[name]
            row1 = None
            for r in ws.iter_rows(min_row=1, max_row=1, values_only=True):
                row1 = r
            if row1 and isinstance(row1[0], str) and row1[0].startswith("settings="):
                parts = [row1[0][len("settings="):]]
                for idx, cell_val in enumerate(row1[1:], start=2):
                    prefix = f"settings{idx}="
                    if isinstance(cell_val, str) and cell_val.startswith(prefix):
                        parts.append(cell_val[len(prefix):])
                    else:
                        break
                settings_str = "".join(parts)
                template_sheet_name = name
                break
        if not template_sheet_name:
            raise ValueError(f"Could not locate template sheet with settings= in A1: {p}")

        params = urllib.parse.parse_qs(settings_str)
        raw_mp = params.get("primaryMarketplaceId", [""])[0]
        mp_id = raw_mp.replace("amzn1.mp.o.", "").strip()
        content_lang = params.get("contentLanguageTag", [""])[0]
        header_lang = params.get("headerLanguageTag", [""])[0]
        attr_row = int(params.get("attributeRow", ["5"])[0])
        data_row = int(params.get("dataRow", ["7"])[0])

        target = MARKETPLACE_BY_ID.get(mp_id)
        ws = wb[template_sheet_name]

        headers: List[str] = []
        for r in ws.iter_rows(min_row=attr_row, max_row=attr_row, values_only=True):
            headers = [str(x or "").strip() for x in r]

        c_sku = _find_col(headers, ("contribution_sku", "item_sku"))
        c_par = _find_col(headers, ("parentage_level",))
        c_psku = _find_col(headers, ("child_parent_sku_relationship", "parent_sku"))
        c_col = next((i for i, h in enumerate(headers) if h.startswith("color[") and h.endswith("#1.value")), None)
        if c_col is None:
            c_col = _find_col(headers, ("color#1.value", "color["))
        c_sz = next((i for i, h in enumerate(headers) if h.startswith(("footwear_size[", "apparel_size[")) and h.endswith("#1.size")), None)
        if c_sz is None:
            c_sz = next((i for i, h in enumerate(headers) if h.endswith("#1.size")), None)
        if c_sz is None:
            c_sz = _find_col(headers, ("footwear_size#1.size", "apparel_size#1.size", "size["))
        if c_sz is not None and (headers[c_sz].endswith("size_system") or headers[c_sz].endswith("size_class")):
            c_sz = next((i for i, h in enumerate(headers) if h.endswith("#1.size") or h.endswith(".size")), c_sz)
        c_img = _find_col(headers, ("main_product_image_locator",))
        c_title = _find_col(headers, ("item_name[",))

        parents: Dict[str, Dict] = {}
        standalone: List[Dict] = []
        total_rows = 0

        for r in ws.iter_rows(min_row=data_row, values_only=True):
            sku = str(r[c_sku] or "").strip() if (c_sku is not None and len(r) > c_sku) else ""
            if not sku:
                continue
            total_rows += 1
            psku = str(r[c_psku] or "").strip() if (c_psku is not None and len(r) > c_psku) else ""
            par = str(r[c_par] or "").strip() if (c_par is not None and len(r) > c_par) else ""
            color = str(r[c_col] or "").strip() if (c_col is not None and len(r) > c_col) else ""
            size = str(r[c_sz] or "").strip() if (c_sz is not None and len(r) > c_sz) else ""
            img = str(r[c_img] or "").strip() if (c_img is not None and len(r) > c_img) else ""
            title = str(r[c_title] or "").strip() if (c_title is not None and len(r) > c_title) else ""

            is_parent = (not psku) and ("parent" in par.lower() or sku.startswith("P-"))
            if is_parent:
                parents.setdefault(sku, {
                    "parent_sku": sku,
                    "title": title,
                    "children": [],
                    "colors": {},
                    "duplicate_color_size": [],
                })
                parents[sku]["title"] = title
            elif psku:
                fam = parents.setdefault(psku, {
                    "parent_sku": psku,
                    "title": "",
                    "children": [],
                    "colors": {},
                    "duplicate_color_size": [],
                })
                child_rec = {
                    "sku": sku,
                    "color": color,
                    "size": size,
                    "main_image": img,
                }
                fam["children"].append(child_rec)
                fam["colors"].setdefault(color or "(empty)", []).append(sku)
            else:
                standalone.append({"sku": sku, "color": color, "size": size, "main_image": img, "title": title})

        # Detect potential duplicate (color, size) pairs within each parent family
        for fam in parents.values():
            seen = {}
            for ch in fam["children"]:
                key = (ch["color"].lower(), ch["size"].lower())
                if key[0] or key[1]:
                    if key in seen:
                        fam["duplicate_color_size"].append({"pair": list(key), "skus": [seen[key], ch["sku"]]})
                    else:
                        seen[key] = ch["sku"]

        return {
            "file": str(p),
            "filename": p.name,
            "sheet": template_sheet_name,
            "marketplace_id": mp_id,
            "content_language": content_lang,
            "header_language": header_lang,
            "target": asdict(target) if target else None,
            "total_sku_rows": total_rows,
            "parent_count": len(parents),
            "standalone_count": len(standalone),
            "families": list(parents.values()),
            "standalone": standalone,
        }
    finally:
        wb.close()


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: template_metadata.py <file_or_folder>", file=sys.stderr)
        sys.exit(1)
    arg = Path(sys.argv[1])
    if arg.is_dir():
        for fp in discover_fillednew_templates(arg):
            meta = parse_template(fp)
            t = meta["target"] or {}
            print(
                f"{meta['filename']:58s} | {t.get('country_code','??'):2s} | "
                f"{t.get('country_name','?'):20s} | {t.get('sc_domain','?'):27s} | "
                f"rows={meta['total_sku_rows']:4d} | families={meta['parent_count']:2d}"
            )
    else:
        meta = parse_template(arg)
        # Compact summary
        out = dict(meta)
        out["families"] = [
            {
                "parent_sku": f["parent_sku"],
                "child_count": len(f["children"]),
                "colors": {k: len(v) for k, v in f["colors"].items()},
                "duplicate_color_size": f["duplicate_color_size"],
            }
            for f in meta["families"]
        ]
        print(json.dumps(out, ensure_ascii=False, indent=2))
