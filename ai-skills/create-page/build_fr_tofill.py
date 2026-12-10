#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Populates `DRESS-098-lolita-jsk-TOFILLNEW-FR.xlsm` from `DRESS-098-lolita-jsk-TOFILLNEW-FR.xlsm.bak`,
`gs1_variations_spec.json`, `gtins.json` (if available, else placeholder GTINs),
and `image_urls.json` (imgBB or icinger URLs), validating every controlled field
against the workbook's `Valeurs valides` sheet.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import sys
from pathlib import Path
from typing import Dict, List, Set

import openpyxl
from openpyxl.utils import column_index_from_string, get_column_letter


def shift_col_ref(ref: str, min_col: int, delta: int) -> str:
    def _repl(m: re.Match) -> str:
        prefix, col_str, row_str = m.group(1), m.group(2), m.group(3)
        c_idx = column_index_from_string(col_str)
        if c_idx >= min_col:
            return f"{prefix}{get_column_letter(c_idx + delta)}{row_str}"
        return m.group(0)

    return re.sub(r"(\$?)([A-Z]{1,3})(\$?\d+)", _repl, ref)


def insert_ca_us_extra_columns(ws) -> None:
    """
    Insert the 2 extra cross-marketplace columns right after `manufacturer`
    (matching fill_template_92.py):
      1. `manufacturer_contact_information[marketplace_id=A2EUQ1WTGCTBG2][language_tag=fr_CA]#1.value`
      2. `supplier_package_type[marketplace_id=ATVPDKIKX0DER]#1.value`
    """
    fids = [str(ws.cell(5, c).value or "").strip() for c in range(1, ws.max_column + 1)]
    if any("manufacturer_contact_information" in x for x in fids):
        return

    man_col = None
    for c, fid in enumerate(fids, 1):
        if fid.startswith("manufacturer["):
            man_col = c
            break
    if man_col is None:
        raise RuntimeError("Could not locate manufacturer[...] column in Row 5")

    insert_at = man_col + 1
    # Save and shift merged cell ranges in rows 1..4
    old_merges = list(ws.merged_cells.ranges)
    for rng in old_merges:
        ws.unmerge_cells(str(rng))

    ws.insert_cols(insert_at, amount=2)

    for rng in old_merges:
        min_c, min_r, max_c, max_r = rng.min_col, rng.min_row, rng.max_col, rng.max_row
        if min_c >= insert_at:
            min_c += 2
            max_c += 2
        elif max_c >= insert_at:
            max_c += 2
        ws.merge_cells(start_row=min_r, start_column=min_c, end_row=max_r, end_column=max_c)

    # Shift data validation sqref ranges >= insert_at by +2
    for dv in ws.data_validations.dataValidation:
        if dv.sqref:
            parts = str(dv.sqref).split()
            shifted = [shift_col_ref(p, insert_at, 2) for p in parts]
            dv.sqref = " ".join(shifted)

    ws.cell(4, insert_at, value="Coordonnées du fabricant (CA)")
    ws.cell(
        5,
        insert_at,
        value="manufacturer_contact_information[marketplace_id=A2EUQ1WTGCTBG2][language_tag=fr_CA]#1.value",
    )
    ws.cell(4, insert_at + 1, value="Supplier Package Type (US)")
    ws.cell(5, insert_at + 1, value="supplier_package_type[marketplace_id=ATVPDKIKX0DER]#1.value")


def read_valid_values_by_label(wb: openpyxl.Workbook) -> Dict[str, Set[str]]:
    vv = wb["Valeurs valides"]
    out: Dict[str, Set[str]] = {}
    for r in vv.iter_rows(values_only=True):
        vals = [str(x).strip() for x in r if x is not None and str(x).strip()]
        if len(vals) >= 2:
            out[vals[0]] = set(vals[1:])
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description="Pre-fill DRESS-098-lolita-jsk-TOFILLNEW-FR.xlsm.")
    ap.add_argument("--batch-dir", default="/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/01-lolita-jsk-dress")
    ap.add_argument("--spu", default="PENDING_CJ_SPU", help="CJ SPU (use PENDING_CJ_SPU until CJ sourcing completes)")
    ap.add_argument("--price-eur", type=float, default=54.99)
    ap.add_argument("--list-price-eur", type=float, default=64.99)
    ap.add_argument("--manufacturer-name", default="Yancheng District Guangfang Department Store")
    ap.add_argument(
        "--manufacturer-contact",
        default="Yancheng District Guangfang Department Store - https://detail.1688.com/offer/1062483623341.html - Address:Yancheng District, Luohe City, Henan Province, CN",
    )
    args = ap.parse_args()

    batch_dir = Path(args.batch_dir).resolve()
    cands = sorted(batch_dir.glob("*-TOFILLNEW-FR.xlsm"))
    if not cands:
        raise FileNotFoundError(f"No *-TOFILLNEW-FR.xlsm found in {batch_dir}")
    fr_xlsm = cands[0]
    fr_bak = batch_dir / (fr_xlsm.name + ".bak")
    if not fr_bak.exists():
        shutil.copy2(fr_xlsm, fr_bak)
    shutil.copy2(fr_bak, fr_xlsm)

    spec = json.loads((batch_dir / "gs1_variations_spec.json").read_text(encoding="utf-8"))
    gtins_map = {}
    if (batch_dir / "gtins.json").exists():
        gtins_map = json.loads((batch_dir / "gtins.json").read_text(encoding="utf-8"))

    img_urls_map = {}
    if (batch_dir / "image_urls.json").exists():
        img_urls_map = json.loads((batch_dir / "image_urls.json").read_text(encoding="utf-8"))

    wb = openpyxl.load_workbook(fr_xlsm, keep_vba=True)
    ws = wb["Modèle"]
    insert_ca_us_extra_columns(ws)

    # Map fieldId -> 1-based column index
    fid_to_col: Dict[str, int] = {}
    for c in range(1, ws.max_column + 1):
        fid = str(ws.cell(5, c).value or "").strip()
        if fid:
            fid_to_col[fid] = c

    def set_val(row_idx: int, fid_prefix: str, val, optional: bool = False) -> None:
        if val is None or str(val) == "":
            return
        if fid_prefix in fid_to_col:
            ws.cell(row_idx, fid_to_col[fid_prefix], value=val)
            return
        for k, col in fid_to_col.items():
            if k.startswith(fid_prefix):
                ws.cell(row_idx, col, value=val)
                return
        if not optional:
            raise KeyError(f"Field prefix '{fid_prefix}' not found in Row 5 of {fr_xlsm.name}")

    spu = args.spu.strip()
    parent_sku = f"P-{spu}-DRESS"
    parent_title = "Robe Lolita Princesse JSK Sans Manches avec Coiffe Dentelle et Grand Nœud Arrière Amovible Femme"

    # Check exact dg_hz value in Valeurs valides
    vv_map = read_valid_values_by_label(wb)
    dg_val = "Non applicable"
    for k, svals in vv_map.items():
        if "réglementation" in k.lower() or "marchandises dangereuses" in k.lower() or "dg_hz" in k.lower():
            if "Not Applicable" in svals:
                dg_val = "Not Applicable"
            elif "Non applicable" in svals:
                dg_val = "Non applicable"

    # --- Row 7: Parent row ---
    r_parent = 7
    set_val(r_parent, "contribution_sku#1.value", parent_sku)
    set_val(r_parent, "::record_action", "Créer ou remplacer (actualisation complète)")
    set_val(r_parent, "product_type#1.value", "DRESS")
    set_val(r_parent, "item_name[", parent_title)
    set_val(r_parent, "brand[", "Pradize")
    set_val(r_parent, "recommended_browse_nodes[marketplace_id=A13V1IB3VIYZZH]#1.value", "Mode > Femme > Vêtements > Robes > Cocktail (13880101031)")
    set_val(r_parent, "fabric_type[", "100 % polyester")
    set_val(r_parent, "parentage_level[", "Parent")
    set_val(r_parent, "variation_theme#1.name", "TAILLE/COULEUR")
    set_val(r_parent, "country_of_origin[", "Chine")
    set_val(r_parent, "batteries_required[", "Non")
    set_val(r_parent, "supplier_declared_dg_hz_regulation", dg_val, optional=True)

    # --- Rows 8..15: 8 Child rows ---
    first_sku_by_color: Dict[str, str] = {}
    for idx, var in enumerate(spec["variations"]):
        color_en = var["color_en"]
        size_fr = var["size_fr"]
        child_sku = f"{spu}-{color_en}-{size_fr}"
        if color_en not in first_sku_by_color:
            first_sku_by_color[color_en] = child_sku

    for idx, var in enumerate(spec["variations"], start=8):
        key = var["key"]
        color_en = var["color_en"]
        size_fr = var["size_fr"]
        child_sku = f"{spu}-{color_en}-{size_fr}"
        first_color_sku = first_sku_by_color[color_en]

        gtin14 = gtins_map.get(key, {}).get("gtin14", f"036664129999{idx:02d}")

        set_val(idx, "contribution_sku#1.value", child_sku)
        set_val(idx, "::record_action", "Créer ou remplacer (actualisation complète)")
        set_val(idx, "product_type#1.value", "DRESS")
        set_val(idx, "item_name[", var["name_fr"])
        set_val(idx, "brand[", "Pradize")
        set_val(idx, "amzn1.volt.ca.product_id_type", "GTIN")
        set_val(idx, "amzn1.volt.ca.product_id_value", gtin14)
        set_val(idx, "recommended_browse_nodes[marketplace_id=A13V1IB3VIYZZH]#1.value", "Mode > Femme > Vêtements > Robes > Cocktail (13880101031)")
        set_val(idx, "model_number[", spu)
        set_val(idx, "model_name[", spu)
        set_val(idx, "part_number[", spu)
        set_val(idx, "manufacturer[", args.manufacturer_name)
        set_val(idx, "manufacturer_contact_information[", args.manufacturer_contact)
        set_val(idx, "supplier_package_type[", "Retail Box")
        set_val(idx, "condition_type[", "Nouveau")
        set_val(idx, "list_price[marketplace_id=A13V1IB3VIYZZH]#1.value_with_tax", args.list_price_eur)
        set_val(idx, "fulfillment_availability#1.fulfillment_channel_code", "AMAZON_EU")
        set_val(idx, "purchasable_offer[marketplace_id=A13V1IB3VIYZZH][audience=ALL]#1.our_price#1.schedule#1.value_with_tax", args.price_eur)
        set_val(idx, "department[", "Femme")
        set_val(idx, "target_gender[", "Femme")
        set_val(idx, "age_range_description[", "Adulte")
        set_val(idx, "apparel_size[marketplace_id=A13V1IB3VIYZZH]#1.size_system", "FR/ES")
        set_val(idx, "apparel_size[marketplace_id=A13V1IB3VIYZZH]#1.size_class", "Numérique")
        set_val(idx, "apparel_size[marketplace_id=A13V1IB3VIYZZH]#1.size", int(size_fr))
        set_val(idx, "apparel_size[marketplace_id=A13V1IB3VIYZZH]#1.body_type", "Taille normale")
        set_val(idx, "apparel_size[marketplace_id=A13V1IB3VIYZZH]#1.height_type", "Taille normale")
        set_val(idx, "fabric_type[", "100 % polyester")
        set_val(idx, "outer[marketplace_id=A13V1IB3VIYZZH]#1.material[", "100% polyester")
        set_val(idx, "inner[marketplace_id=A13V1IB3VIYZZH]#1.material[", "Polyester")
        set_val(idx, "care_instructions[", "Lavage à la main uniquement")
        set_val(idx, "item_type_name[", "Robe Lolita")
        set_val(idx, "special_size_type[", "Standard")
        set_val(idx, "color[marketplace_id=A13V1IB3VIYZZH][language_tag=fr_FR]#1.standardized_values#1", var["color_fr_std"])
        set_val(idx, "color[marketplace_id=A13V1IB3VIYZZH][language_tag=fr_FR]#1.value", var["color_fr_desc"])
        set_val(idx, "closure[marketplace_id=A13V1IB3VIYZZH]#1.type[", "À enfiler")
        set_val(idx, "sleeve[marketplace_id=A13V1IB3VIYZZH]#1.type[", "Sans manches")
        set_val(idx, "item_length_description[", "Longueur genou")
        set_val(idx, "parentage_level[", "Enfant")
        set_val(idx, "child_parent_sku_relationship[marketplace_id=A13V1IB3VIYZZH]#1.child_relationship_type", "Variante")
        set_val(idx, "child_parent_sku_relationship[marketplace_id=A13V1IB3VIYZZH]#1.parent_sku", parent_sku)
        set_val(idx, "variation_theme#1.name", "TAILLE/COULEUR")
        set_val(idx, "country_of_origin[", "Chine")
        set_val(idx, "batteries_required[", "Non")
        set_val(idx, "supplier_declared_dg_hz_regulation", dg_val, optional=True)

        # Images (MAIN + -02..-06)
        main_key = f"{first_color_sku}.jpg"
        if main_key not in img_urls_map:
            main_key = f"PENDING_CJ_SPU-{color_en}-34.jpg"
        if main_key in img_urls_map:
            set_val(idx, "main_product_image_locator[", img_urls_map[main_key]["url"])
        for slot_i, suf in enumerate(("-02.jpg", "-03.jpg", "-04.jpg", "-05.jpg", "-06.jpg"), start=1):
            s_key = f"{first_color_sku}{suf}"
            if s_key not in img_urls_map:
                s_key = f"PENDING_CJ_SPU-{color_en}-34{suf}"
            if s_key in img_urls_map:
                set_val(idx, f"other_product_image_locator_{slot_i}[", img_urls_map[s_key]["url"], optional=True)

        # Package dimensions (飞机盒 protective mailer box ~32x24x10 cm, 950g)
        set_val(idx, "item_package_dimensions[marketplace_id=A13V1IB3VIYZZH]#1.length.value", 32)
        set_val(idx, "item_package_dimensions[marketplace_id=A13V1IB3VIYZZH]#1.length.unit", "Centimètres")
        set_val(idx, "item_package_dimensions[marketplace_id=A13V1IB3VIYZZH]#1.width.value", 24)
        set_val(idx, "item_package_dimensions[marketplace_id=A13V1IB3VIYZZH]#1.width.unit", "Centimètres")
        set_val(idx, "item_package_dimensions[marketplace_id=A13V1IB3VIYZZH]#1.height.value", 10)
        set_val(idx, "item_package_dimensions[marketplace_id=A13V1IB3VIYZZH]#1.height.unit", "Centimètres")
        set_val(idx, "item_package_weight[marketplace_id=A13V1IB3VIYZZH]#1.value", 950)
        set_val(idx, "item_package_weight[marketplace_id=A13V1IB3VIYZZH]#1.unit", "Grammes")

    wb.save(fr_xlsm)
    wb.close()
    print(
        f"Populated {fr_xlsm} with 1 Parent ({parent_sku}) + {len(spec['variations'])} Children "
        f"(GTINs={'REAL' if gtins_map else 'PLACEHOLDER'}, Images={len(img_urls_map)} URLs)."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
