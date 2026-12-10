#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
One-command finalizer once the CJ sourcing SPU arrives:
  1. Renames photoshoot & template preview `.jpg` files (`PENDING_CJ_SPU-*` -> `{CJ_SPU}-*`).
  2. Updates `image_urls.json` keys (and re-uploads or remaps if using icinger).
  3. Re-runs `build_fr_tofill.py --spu {CJ_SPU}` with real GS1 GTINs.
  4. Appends the SPU + thumbnail + English manufacturer contact to `suppliers-pradize-clothes.xlsx`.
"""

from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent


def main() -> int:
    ap = argparse.ArgumentParser(description="Swap PENDING_CJ_SPU to the real CJ SPU across images, templates, and GPSR.")
    ap.add_argument("--spu", required=True, help="Real CJ SPU code (e.g. CJLY1234567)")
    ap.add_argument("--batch-dir", default="/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/01-lolita-jsk-dress")
    ap.add_argument("--photoshoot-dir", default="/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-photoshots-full-ai/01-lolita-jsk-dress")
    ap.add_argument("--manufacturer-name", default="Yancheng District Guangfang Department Store")
    ap.add_argument(
        "--manufacturer-contact",
        default="Yancheng District Guangfang Department Store - https://detail.1688.com/offer/1062483623341.html - Address:Yancheng District, Luohe City, Henan Province, CN",
    )
    ap.add_argument("--supplier-link", default="https://detail.1688.com/offer/1062483623341.html")
    args = ap.parse_args()

    spu = args.spu.strip()
    batch_dir = Path(args.batch_dir).resolve()
    photo_dir = Path(args.photoshoot_dir).resolve()

    # 1. Rename PENDING_CJ_SPU-*.jpg in flat photoshoot dir & template images/
    for folder in [photo_dir, batch_dir / "images"]:
        if not folder.exists():
            continue
        for p in sorted(folder.glob("PENDING_CJ_SPU-*.jpg")):
            new_name = p.name.replace("PENDING_CJ_SPU-", f"{spu}-")
            p.rename(folder / new_name)
            print(f"Renamed {p.name} -> {new_name} in {folder}")

    # 2. Update image_urls.json keys (keep existing imgBB URLs!)
    img_json = batch_dir / "image_urls.json"
    if img_json.exists():
        old_map = json.loads(img_json.read_text(encoding="utf-8"))
        new_map = {}
        for k, v in old_map.items():
            nk = k.replace("PENDING_CJ_SPU-", f"{spu}-")
            if "local_path" in v:
                v["local_path"] = v["local_path"].replace("PENDING_CJ_SPU-", f"{spu}-")
            new_map[nk] = v
        img_json.write_text(json.dumps(new_map, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Updated {len(new_map)} keys in {img_json}")

    # 2b. Rename PENDING_CJ_SPU keys inside local batch AI caches (.ini)
    for ini_name in ("aiImageDescriptions.ini", "bulletPoints.ini", "filledTexts.ini", "selectedValues.ini"):
        ini_p = batch_dir / ini_name
        if ini_p.exists():
            txt = ini_p.read_text(encoding="utf-8", errors="replace")
            if "PENDING_CJ_SPU" in txt:
                ini_p.write_text(txt.replace("PENDING_CJ_SPU", spu), encoding="utf-8")
                print(f"Updated PENDING_CJ_SPU -> {spu} in {ini_p.name}")

    # 2c. Populate real SKU in gs1_variations_spec.json and refresh GS1 import workbook
    gs1_spec_p = batch_dir / "gs1_variations_spec.json"
    if gs1_spec_p.exists():
        spec = json.loads(gs1_spec_p.read_text(encoding="utf-8"))
        for v in spec.get("variations", []):
            key = v.get("key", "")
            if key:
                v["sku"] = f"{spu}-{key}"
        gs1_spec_p.write_text(json.dumps(spec, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(f"Updated SKU fields in {gs1_spec_p.name}")
        subprocess.run(
            [
                sys.executable,
                str(SCRIPT_DIR / "gs1_gtin_manager.py"),
                "prepare",
                "--spec-json", str(gs1_spec_p),
                "--out-xlsx", str(batch_dir / "Modele_import_GS1__FranceFILLED.xlsx"),
            ],
            check=True,
        )

    # 3. Rebuild TOFILLNEW-FR.xlsm with real SPU
    subprocess.run(
        [
            sys.executable,
            str(SCRIPT_DIR / "build_fr_tofill.py"),
            "--batch-dir", str(batch_dir),
            "--spu", spu,
            "--manufacturer-name", args.manufacturer_name,
            "--manufacturer-contact", args.manufacturer_contact,
        ],
        check=True,
    )

    # 4. Update GPSR suppliers-pradize-clothes.xlsx
    main_pink = batch_dir / "images" / f"{spu}-PINK-34.jpg"
    if main_pink.exists():
        subprocess.run(
            [
                sys.executable,
                str(SCRIPT_DIR / "update_clothes_supplier.py"),
                "--spu", spu,
                "--manufacturer", args.manufacturer_contact,
                "--link", args.supplier_link,
                "--photo", str(main_pink),
            ],
            check=True,
        )

    print(f"\nAll assets finalized for SPU={spu}!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
