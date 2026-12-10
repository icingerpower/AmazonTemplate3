#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
GS1 France CodeOnline GTIN Manager (`https://codeonline-gtin.gs1.fr/dashboard/list`).

Subcommands:
  1. `prepare`:
     Builds `Modele_import_GS1__FranceFILLED.xlsx` from a clean template and a
     variations JSON file (`[{"key": "PINK-34", "name_fr": "...", "sku": "..."}]`),
     using GPC category code (e.g. `10001333` for Dresses / Robes), brand `Pradize`,
     net content `1 PIECE`.
  2. `search-category`:
     Opens `https://codeonline-gtin.gs1.fr/dashboard/product/categories` in the
     user's Chrome browser to search for a GPC category code when creating a brand
     new product category not present in past templates.
  3. `import-and-export`:
     Uploads `Modele_import_GS1__FranceFILLED.xlsx` on
     `https://codeonline-gtin.gs1.fr/dashboard/list`, waits for GTIN generation,
     exports `Mes-derniers-produits-*.xlsx`, and writes `gtins.json` with both
     13-digit EAN (`3666412...`) and 14-digit GTIN (`03666412...`).
  4. `parse-export`:
     Parses an existing `Mes-derniers-produits-*.xlsx` export into `gtins.json`.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import sys
import time
from pathlib import Path
from typing import Dict, List

import openpyxl

from chrome_cdp import CaptchaBlockedError, ChromeCdpUnavailableError, attach_user_chrome, check_for_captcha_or_login

GS1_LIST_URL = "https://codeonline-gtin.gs1.fr/dashboard/list"
GS1_CATEGORIES_URL = "https://codeonline-gtin.gs1.fr/dashboard/product/categories"
DEFAULT_BLANK_MODEL = "/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates/92-kitten-heels-closed/Modele_import_GS1__France.xlsx"


def to_gtin14(ean_or_gtin: str) -> str:
    s = re.sub(r"\s+", "", str(ean_or_gtin or "").strip())
    if s.endswith(".0"):
        s = s[:-2]
    if len(s) == 13 and s.isdigit():
        return "0" + s
    return s


def to_ean13(ean_or_gtin: str) -> str:
    s = re.sub(r"\s+", "", str(ean_or_gtin or "").strip())
    if s.endswith(".0"):
        s = s[:-2]
    if len(s) == 14 and s.startswith("0") and s.isdigit():
        return s[1:]
    return s


def cmd_prepare(args: argparse.Namespace) -> int:
    spec = json.loads(Path(args.spec_json).read_text(encoding="utf-8"))
    brand = spec.get("brand", "Pradize")
    cat_code = str(spec["category_code"]).strip()
    variations: List[dict] = spec["variations"]

    blank_src = Path(args.blank_template)
    out_xlsx = Path(args.out_xlsx)
    shutil.copy2(blank_src, out_xlsx)

    wb = openpyxl.load_workbook(out_xlsx)
    ws = wb["Liste de produits"]

    # Clear any pre-existing cell values from rows 3..max without deleting template rows
    for r in range(3, min(ws.max_row + 1, 200)):
        for c in range(1, 16):
            cell = ws.cell(row=r, column=c)
            if cell.value is not None:
                cell.value = None

    for idx, var in enumerate(variations, start=3):
        name_fr = var["name_fr"].strip()
        if len(name_fr) > 200:
            raise ValueError(f"GS1 Nom produit exceeds 200 chars ({len(name_fr)}): {name_fr}")
        ws.cell(row=idx, column=1, value=None)              # GTIN empty on creation
        ws.cell(row=idx, column=2, value=cat_code)          # Code de la catégorie du produit (string)
        ws.cell(row=idx, column=3, value=name_fr)           # Nom produit
        ws.cell(row=idx, column=4, value=brand)             # Marque principale
        ws.cell(row=idx, column=11, value=1)                # Valeur du contenu net
        ws.cell(row=idx, column=12, value="PIECE")          # Unité de mesure du contenu net
        if var.get("sku"):
            ws.cell(row=idx, column=14, value=str(var["sku"]).strip())   # SKU

    wb.save(out_xlsx)
    wb.close()
    print(f"Prepared {out_xlsx} with {len(variations)} variation rows (category={cat_code}, brand={brand}).")
    return 0


def parse_export_xlsx(export_xlsx: Path, spec_variations: List[dict]) -> Dict[str, dict]:
    wb = openpyxl.load_workbook(export_xlsx, read_only=True, data_only=True)
    ws = wb["Liste de produits"] if "Liste de produits" in wb.sheetnames else wb[wb.sheetnames[0]]
    rows = list(ws.iter_rows(values_only=True))
    wb.close()

    by_sku: Dict[str, str] = {}
    by_name: Dict[str, str] = {}
    for r in rows[2:]:
        if not r or not r[0]:
            continue
        raw_gtin = str(r[0]).strip()
        if not re.match(r"^\d{12,14}(\.0)?$", raw_gtin):
            continue
        nom = str(r[2] or "").strip()
        sku = str(r[13] or "").strip() if len(r) > 13 and r[13] is not None else ""
        if sku and sku not in by_sku:
            by_sku[sku] = raw_gtin
        if nom and nom not in by_name:
            by_name[nom] = raw_gtin

    mapped: Dict[str, dict] = {}
    for var in spec_variations:
        key = var["key"]
        sku = var.get("sku", "")
        nom = var["name_fr"].strip()
        found = by_sku.get(sku) if sku else None
        if not found:
            found = by_name.get(nom)
        if found:
            mapped[key] = {
                "ean13": to_ean13(found),
                "gtin14": to_gtin14(found),
                "name_fr": nom,
                "sku_at_creation": sku,
            }
    return mapped


def cmd_parse_export(args: argparse.Namespace) -> int:
    spec = json.loads(Path(args.spec_json).read_text(encoding="utf-8"))
    variations = spec["variations"]
    mapped = parse_export_xlsx(Path(args.export_xlsx), variations)
    out_json = Path(args.out_json)
    out_json.write_text(json.dumps(mapped, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"Matched {len(mapped)}/{len(variations)} variations from {args.export_xlsx} -> {out_json}")
    return 0 if len(mapped) == len(variations) else 1


def cmd_search_category(args: argparse.Namespace) -> int:
    try:
        with attach_user_chrome(args.cdp) as (_, ctx):
            pg = ctx.new_page()
            try:
                pg.goto(GS1_CATEGORIES_URL, wait_until="domcontentloaded", timeout=30000)
                time.sleep(3.0)
                check_for_captcha_or_login(pg, "GS1-categories")
                # Type query into search box if present
                inputs = pg.locator("input[type='text'], input[type='search']")
                if inputs.count() > 0:
                    inputs.first.fill(args.query)
                    inputs.first.press("Enter")
                    time.sleep(3.0)
                text = pg.evaluate("() => document.body ? document.body.innerText.slice(0, 6000) : ''")
                print(text)
            finally:
                pg.close()
    except (CaptchaBlockedError, ChromeCdpUnavailableError) as e:
        print(str(e), file=sys.stderr)
        return 42
    return 0


def cmd_import_and_export(args: argparse.Namespace) -> int:
    spec = json.loads(Path(args.spec_json).read_text(encoding="utf-8"))
    variations = spec["variations"]
    import_xlsx = Path(args.import_xlsx).resolve()
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    try:
        with attach_user_chrome(args.cdp) as (_, ctx):
            pg = None
            opened_new = False
            for existing in ctx.pages:
                if "codeonline-gtin.gs1.fr" in (existing.url or ""):
                    pg = existing
                    break
            if pg is None:
                pg = ctx.new_page()
                opened_new = True

            pg.goto(GS1_LIST_URL, wait_until="domcontentloaded", timeout=35000)
            time.sleep(3.5)
            check_for_captcha_or_login(pg, "GS1-dashboard")

            # Dump visible buttons/controls when --inspect-only is set so we never guess blindly
            if args.inspect_only:
                dom_summary = pg.evaluate(
                    """() => {
                        const btns = Array.from(document.querySelectorAll('button, a, [role="button"], input[type="file"]'))
                            .map(el => ({
                                tag: el.tagName,
                                text: (el.innerText || el.getAttribute('aria-label') || '').trim().slice(0, 80),
                                href: el.getAttribute('href') || '',
                                type: el.getAttribute('type') || '',
                                id: el.id || '',
                                cls: (el.className || '').toString().slice(0, 80)
                            }))
                            .filter(x => x.text || x.type === 'file' || x.href);
                        return { url: window.location.href, title: document.title, controls: btns };
                    }"""
                )
                print(json.dumps(dom_summary, ensure_ascii=False, indent=2))
                if opened_new:
                    pg.close()
                return 0

            # 1. Trigger Import button / file chooser
            import_btn = pg.locator("button:has-text('Importer'), a:has-text('Importer'), [role='button']:has-text('Importer')").first
            import_btn.click(timeout=15000)
            time.sleep(1.8)

            file_input = pg.locator("input[type='file']").first
            file_input.set_input_files(str(import_xlsx))
            time.sleep(2.5)

            # Confirm upload / validation button inside modal if present
            confirm_loc = pg.locator(
                "button:has-text('Importer'), button:has-text('Valider'), button:has-text('Confirmer'), button:has-text('Continuer')"
            )
            if confirm_loc.count() > 0:
                for i in range(confirm_loc.count()):
                    b = confirm_loc.nth(i)
                    if b.is_visible() and b.is_enabled():
                        b.click()
                        break

            print("Waiting for GS1 France import processing...")
            time.sleep(8.0)

            # Reload list page and trigger Export ("Exporter" / "Mes derniers produits")
            pg.goto(GS1_LIST_URL, wait_until="domcontentloaded", timeout=35000)
            time.sleep(4.0)

            with pg.expect_download(timeout=45000) as dl_info:
                exp_btn = pg.locator(
                    "button:has-text('Exporter'), a:has-text('Exporter'), button:has-text('Télécharger')"
                ).first
                exp_btn.click(timeout=15000)
                time.sleep(1.5)
                # Click secondary modal export confirmation if shown
                sub_exp = pg.locator("button:has-text('Exporter'), button:has-text('Valider'), a:has-text('xlsx')").last
                if sub_exp.is_visible():
                    try:
                        sub_exp.click(timeout=4000)
                    except Exception:
                        pass

            download = dl_info.value
            stamp = time.strftime("%d_%m_%Y")
            export_path = out_dir / f"Mes-derniers-produits-{stamp}.xlsx"
            download.save_as(str(export_path))
            print(f"Downloaded GS1 export -> {export_path}")

            if opened_new:
                pg.close()

    except (CaptchaBlockedError, ChromeCdpUnavailableError) as e:
        print(str(e), file=sys.stderr)
        return 42

    mapped = parse_export_xlsx(export_path, variations)
    gtins_json = out_dir / "gtins.json"
    gtins_json.write_text(json.dumps(mapped, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"Saved {len(mapped)}/{len(variations)} assigned GTINs -> {gtins_json}")
    return 0 if len(mapped) == len(variations) else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="GS1 France CodeOnline GTIN creation & export tool.")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_prep = sub.add_parser("prepare")
    p_prep.add_argument("--spec-json", required=True)
    p_prep.add_argument("--out-xlsx", required=True)
    p_prep.add_argument("--blank-template", default=DEFAULT_BLANK_MODEL)

    p_cat = sub.add_parser("search-category")
    p_cat.add_argument("--query", required=True)
    p_cat.add_argument("--cdp", default=None)

    p_imp = sub.add_parser("import-and-export")
    p_imp.add_argument("--spec-json", required=True)
    p_imp.add_argument("--import-xlsx", required=True)
    p_imp.add_argument("--out-dir", required=True)
    p_imp.add_argument("--inspect-only", action="store_true")
    p_imp.add_argument("--cdp", default=None)

    p_parse = sub.add_parser("parse-export")
    p_parse.add_argument("--spec-json", required=True)
    p_parse.add_argument("--export-xlsx", required=True)
    p_parse.add_argument("--out-json", required=True)

    args = ap.parse_args()
    if args.cmd == "prepare":
        return cmd_prepare(args)
    if args.cmd == "search-category":
        return cmd_search_category(args)
    if args.cmd == "import-and-export":
        return cmd_import_and_export(args)
    if args.cmd == "parse-export":
        return cmd_parse_export(args)
    return 1


if __name__ == "__main__":
    sys.exit(main())
