#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Header-aware GPSR manufacturer workbook updater for `/home/cedric/Dropbox/freelancers/projects/amazon/product-GPSR/manufacturer/*.xlsx`
(e.g. `suppliers-pradize-clothes.xlsx` and `suppliers-pradize-shoes.xlsx`).

Resolves columns dynamically from Row 1 headers (`sku`/`SKU`, `Manufacturer`,
`Purchase link`/`Purchase Link`, `Image`/`Product Image`) so column-order
differences between clothes (`Image | sku | Manufacturer | Purchase link`) and
shoes (`Product Image | Manufacturer | SKU | Purchase Link`) are never mixed up.
"""

from __future__ import annotations

import argparse
import os
import shutil
import sys
from pathlib import Path
from typing import Dict

import openpyxl
from openpyxl.drawing.image import Image as XLImage
from openpyxl.drawing.spreadsheet_drawing import AnchorMarker, TwoCellAnchor
from openpyxl.styles import Alignment
from PIL import Image

DEFAULT_CLOTHES_XLSX = "/home/cedric/Dropbox/freelancers/projects/amazon/product-GPSR/manufacturer/suppliers-pradize-clothes.xlsx"


def resolve_columns(ws) -> Dict[str, int]:
    col_map: Dict[str, int] = {}
    for col_idx in range(1, ws.max_column + 1):
        raw = str(ws.cell(1, col_idx).value or "").strip().lower()
        if not raw:
            continue
        if "image" in raw and "image" not in col_map:
            col_map["image"] = col_idx
        elif raw == "sku" or raw.startswith("sku"):
            col_map["sku"] = col_idx
        elif "manufacturer" in raw:
            col_map["manufacturer"] = col_idx
        elif "link" in raw or "url" in raw:
            col_map["link"] = col_idx
    missing = [k for k in ("image", "sku", "manufacturer", "link") if k not in col_map]
    if missing:
        raise RuntimeError(f"Could not resolve columns {missing} in Row 1 of {ws.title}: {col_map}")
    return col_map


def make_thumbnail(src_photo: Path, dst_thumb: Path) -> Path:
    dst_thumb.parent.mkdir(parents=True, exist_ok=True)
    with Image.open(src_photo) as im:
        rgb = im.convert("RGB")
        rgb.thumbnail((400, 400), Image.Resampling.LANCZOS)
        rgb.save(dst_thumb, "JPEG", quality=90)
    return dst_thumb


def main() -> int:
    ap = argparse.ArgumentParser(description="Append a new SPU manufacturer entry to a GPSR suppliers workbook.")
    ap.add_argument("--workbook", default=DEFAULT_CLOTHES_XLSX)
    ap.add_argument("--spu", required=True, help="CJ SPU prefix, e.g. CJNS1234567")
    ap.add_argument("--manufacturer", required=True, help="English manufacturer line: 'Name - Phone:... - Address:..., CN'")
    ap.add_argument("--link", required=True, help="1688 contactinfo.htm or offer URL")
    ap.add_argument("--photo", required=True, help="Path to main product .jpg for Col A thumbnail")
    ap.add_argument("--thumb-dir", default="/tmp/gspr_thumbs")
    args = ap.parse_args()

    wb_path = Path(args.workbook).resolve()
    photo_path = Path(args.photo).resolve()
    if not wb_path.exists():
        raise FileNotFoundError(f"Suppliers workbook not found: {wb_path}")
    if not photo_path.exists():
        raise FileNotFoundError(f"Product photo not found: {photo_path}")

    bak_path = wb_path.with_name(wb_path.name + ".pre_create_page.bak")
    if not bak_path.exists():
        shutil.copy2(wb_path, bak_path)
        print(f"Created safety backup -> {bak_path}")

    wb = openpyxl.load_workbook(wb_path)
    ws = wb[wb.sheetnames[0]]
    cols = resolve_columns(ws)

    existing_skus = set()
    last_populated_row = 1
    for r in range(2, ws.max_row + 1):
        man_val = ws.cell(r, cols["manufacturer"]).value
        sku_val = ws.cell(r, cols["sku"]).value
        if man_val is not None or sku_val is not None:
            last_populated_row = r
            if sku_val:
                for tok in str(sku_val).replace(",", "\n").replace(";", "\n").replace("/", "\n").splitlines():
                    t = tok.strip().rstrip("*-").strip()
                    if t:
                        existing_skus.add(t.upper())

    spu_clean = args.spu.strip()
    if spu_clean.upper() in existing_skus:
        print(f"SPU {spu_clean} already exists in {wb_path.name}; skipping duplicate append.")
        wb.close()
        return 0

    target_row = last_populated_row + 1
    thumb_path = make_thumbnail(photo_path, Path(args.thumb_dir) / f"{spu_clean}.jpg")

    center_align = Alignment(vertical="center", wrap_text=False)
    ws.row_dimensions[target_row].height = 95.0

    c_sku = ws.cell(row=target_row, column=cols["sku"], value=spu_clean)
    c_man = ws.cell(row=target_row, column=cols["manufacturer"], value=args.manufacturer.strip())
    c_lnk = ws.cell(row=target_row, column=cols["link"], value=args.link.strip())
    c_sku.alignment = center_align
    c_man.alignment = center_align
    c_lnk.alignment = center_align

    img_col0 = cols["image"] - 1
    xl_img = XLImage(str(thumb_path))
    xl_img.anchor = TwoCellAnchor(
        editAs="oneCell",
        _from=AnchorMarker(col=img_col0, colOff=190440, row=target_row - 1, rowOff=45000),
        to=AnchorMarker(col=img_col0, colOff=1376280, row=target_row - 1, rowOff=1188000),
    )
    ws.add_image(xl_img)

    wb.save(wb_path)
    wb.close()
    print(
        f"Added row {target_row} to {wb_path.name} "
        f"(cols={cols}): SPU={spu_clean} | Manufacturer={args.manufacturer[:70]}..."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
