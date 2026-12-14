#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Surgical OOXML (.xlsm) and AI buffer (filledTexts.ini) fixer for duplicate
(color#1.value, size) collisions within Amazon variation families.

Preserves every non-modified file inside each .xlsm zip byte-for-byte
(styles, drawings, media, Row 1 settings, formulas, data validations) by
patching only `xl/sharedStrings.xml` (appending the new unique color string)
and the exact color cell `<v>` indices in the template worksheet XML.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import sys
import tempfile
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from template_metadata import discover_fillednew_templates, parse_template

NS_MAIN = "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
NS_REL = "http://schemas.openxmlformats.org/officeDocument/2006/relationships"


def _col_index_to_letters(idx0: int) -> str:
    """0-based column index -> Excel column letters (0 -> 'A', 62 -> 'BK')."""
    n = idx0 + 1
    out = []
    while n > 0:
        n, rem = divmod(n - 1, 26)
        out.append(chr(ord("A") + rem))
    return "".join(reversed(out))


def _find_template_sheet_zip_path(z: zipfile.ZipFile, sheet_name: str) -> str:
    wb_root = ET.fromstring(z.read("xl/workbook.xml"))
    rels_root = ET.fromstring(z.read("xl/_rels/workbook.xml.rels"))
    rid_to_target = {
        rel.attrib["Id"]: rel.attrib["Target"]
        for rel in rels_root
        if "Id" in rel.attrib and "Target" in rel.attrib
    }
    for sh in wb_root.findall(f".//{{{NS_MAIN}}}sheet"):
        if sh.attrib.get("name") == sheet_name:
            rid = sh.attrib.get(f"{{{NS_REL}}}id")
            target = rid_to_target[rid]
            return target if target.startswith("xl/") else f"xl/{target.lstrip('/')}"
    raise ValueError(f"Sheet {sheet_name!r} not found in xl/workbook.xml")


def patch_xlsm_color_cells(
    xlsm_path: Path,
    sku_to_new_color: Dict[str, str],
    backup_dir: Optional[Path] = None,
) -> Dict[str, object]:
    """
    Surgically update the `color[...]#1.value` cell for each SKU in `sku_to_new_color`.
    Leaves every other XML file, drawing, style, and Row 1 settings byte-for-byte untouched.
    """
    meta = parse_template(xlsm_path)
    sheet_name = meta["sheet"]

    if backup_dir:
        backup_dir.mkdir(parents=True, exist_ok=True)
        bak = backup_dir / xlsm_path.name
        if not bak.exists():
            shutil.copy2(xlsm_path, bak)

    with zipfile.ZipFile(xlsm_path, "r") as zin:
        sheet_zip_path = _find_template_sheet_zip_path(zin, sheet_name)
        ss_bytes = zin.read("xl/sharedStrings.xml")
        sh_bytes = zin.read(sheet_zip_path)

        # Parse sharedStrings to build string -> index lookup
        ss_root = ET.fromstring(ss_bytes)
        ns = {"m": NS_MAIN}
        strings = [
            "".join(t.text or "" for t in si.findall(".//m:t", ns))
            for si in ss_root.findall("m:si", ns)
        ]
        str_to_idx: Dict[str, int] = {}
        for i, s in enumerate(strings):
            str_to_idx.setdefault(s, i)

        # Find attribute header row (row 5) to locate exact color#1.value column letters
        sh_text = sh_bytes.decode("utf-8")
        # Locate row 5 XML
        m_r5 = re.search(r'<row\b[^>]*\br="5"[^>]*>.*?</row>', sh_text, flags=re.DOTALL)
        if not m_r5:
            raise ValueError(f"Header row 5 not found in {sheet_zip_path} of {xlsm_path}")
        r5_el = ET.fromstring(
            m_r5.group(0).replace("<row ", f'<row xmlns="{NS_MAIN}" ', 1)
        )
        color_col_letters: Optional[str] = None
        sku_col_letters: str = "A"
        for c in r5_el.findall("m:c", ns):
            ref = c.attrib.get("r", "")
            col_l = re.sub(r"\d+$", "", ref)
            v = c.find("m:v", ns)
            t = c.attrib.get("t")
            val = ""
            if t == "s" and v is not None and v.text is not None:
                val = strings[int(v.text)].strip()
            elif t == "inlineStr":
                val = "".join(x.text or "" for x in c.findall(".//m:t", ns)).strip()
            if val in ("contribution_sku#1.value", "item_sku"):
                sku_col_letters = col_l
            if val.startswith("color[") and val.endswith("#1.value"):
                color_col_letters = col_l
        if not color_col_letters:
            raise ValueError(f"Could not locate color[...]#1.value column in {xlsm_path}")

        # Ensure every new color string exists in sharedStrings.xml (append if absent)
        appended_xml_parts: List[str] = []
        new_color_idx: Dict[str, int] = {}
        next_idx = len(strings)
        for new_val in sorted(set(sku_to_new_color.values())):
            if new_val in str_to_idx:
                new_color_idx[new_val] = str_to_idx[new_val]
            else:
                new_color_idx[new_val] = next_idx
                str_to_idx[new_val] = next_idx
                esc = (
                    new_val.replace("&", "&amp;")
                    .replace("<", "&lt;")
                    .replace(">", "&gt;")
                )
                appended_xml_parts.append(f"<si><t>{esc}</t></si>")
                next_idx += 1

        # Build fast map of target SKU sharedString index -> (sku, new_color_str_idx)
        sku_idx_map: Dict[str, Tuple[str, int]] = {}
        for sku, new_val in sku_to_new_color.items():
            if sku in str_to_idx:
                sku_idx_map[str(str_to_idx[sku])] = (sku, new_color_idx[new_val])

        # Surgically rewrite ONLY matching rows' color cell <v>
        updated_skus: List[str] = []

        def replace_row(match: re.Match) -> str:
            row_xml = match.group(0)
            m_rn = re.search(r'\br="(\d+)"', row_xml)
            if not m_rn:
                return row_xml
            rnum = m_rn.group(1)
            # Check SKU cell in this row
            m_sku = re.search(
                rf'<c\b[^>]*\br="{sku_col_letters}{rnum}"[^>]*>.*?<v>(\d+)</v>.*?</c>',
                row_xml,
                flags=re.DOTALL,
            )
            if not m_sku:
                return row_xml
            s_idx = m_sku.group(1)
            if s_idx not in sku_idx_map:
                return row_xml
            sku_name, target_val_idx = sku_idx_map[s_idx]

            cell_pat = re.compile(
                rf'(<c\b[^>]*\br="{color_col_letters}{rnum}"[^>]*>.*?<v>)\d+(</v>.*?</c>)',
                flags=re.DOTALL,
            )
            new_row_xml, n_sub = cell_pat.subn(rf"\g<1>{target_val_idx}\g<2>", row_xml, count=1)
            if n_sub == 1:
                updated_skus.append(sku_name)
                return new_row_xml
            raise RuntimeError(
                f"Found target SKU {sku_name} on row {rnum} in {xlsm_path.name}, "
                f"but could not patch cell {color_col_letters}{rnum}"
            )

        new_sh_text = re.sub(r"<row\b[^>]*>.*?</row>", replace_row, sh_text, flags=re.DOTALL)

        # Update sharedStrings.xml only if we appended new strings
        if appended_xml_parts:
            ss_text = ss_bytes.decode("utf-8")
            old_unique = len(strings)
            new_unique = next_idx
            # Update uniqueCount attribute
            ss_text = re.sub(
                r'\buniqueCount="\d+"',
                f'uniqueCount="{new_unique}"',
                ss_text,
                count=1,
            )
            # Also bump count if present (safe & consistent)
            m_cnt = re.search(r'\bcount="(\d+)"', ss_text)
            if m_cnt:
                ss_text = re.sub(
                    r'\bcount="\d+"',
                    f'count="{int(m_cnt.group(1)) + len(appended_xml_parts)}"',
                    ss_text,
                    count=1,
                )
            insert_pos = ss_text.rfind("</sst>")
            if insert_pos < 0:
                raise ValueError("Malformed sharedStrings.xml: missing </sst>")
            ss_text = ss_text[:insert_pos] + "".join(appended_xml_parts) + ss_text[insert_pos:]
            new_ss_bytes = ss_text.encode("utf-8")
        else:
            new_ss_bytes = ss_bytes

        # Write atomically to a temp zip, preserving compression & metadata for all untouched entries
        fd, tmp_name = tempfile.mkstemp(suffix=".xlsm", dir=str(xlsm_path.parent))
        os.close(fd)
        tmp_path = Path(tmp_name)
        try:
            with zipfile.ZipFile(tmp_path, "w", compression=zipfile.ZIP_DEFLATED) as zout:
                for info in zin.infolist():
                    if info.filename == sheet_zip_path:
                        zout.writestr(info, new_sh_text.encode("utf-8"))
                    elif info.filename == "xl/sharedStrings.xml":
                        zout.writestr(info, new_ss_bytes)
                    else:
                        zout.writestr(info, zin.read(info.filename))
            os.replace(tmp_path, xlsm_path)
        except Exception:
            if tmp_path.exists():
                tmp_path.unlink()
            raise

    return {
        "file": str(xlsm_path),
        "sheet": sheet_name,
        "color_col": color_col_letters,
        "updated_rows": len(updated_skus),
        "appended_shared_strings": len(appended_xml_parts),
    }


def patch_filled_texts_ini(
    ini_path: Path,
    key_to_new_value: Dict[str, str],
    backup_dir: Optional[Path] = None,
) -> Dict[str, object]:
    """
    Update specific QSettings `color#1.value` lines in `filledTexts.ini`,
    preserving exact QSettings formatting (`key={\"value\":\"...\"}`).
    """
    if backup_dir:
        backup_dir.mkdir(parents=True, exist_ok=True)
        bak = backup_dir / ini_path.name
        if not bak.exists():
            shutil.copy2(ini_path, bak)

    lines = ini_path.read_text(encoding="utf-8").splitlines(keepends=True)
    updated: List[Dict[str, str]] = []
    out_lines: List[str] = []
    for ln in lines:
        eq = ln.find("=")
        if eq > 0:
            k = ln[:eq]
            if k in key_to_new_value:
                new_val = key_to_new_value[k]
                old_rhs = ln[eq + 1 :].rstrip("\r\n")
                eol = "\r\n" if ln.endswith("\r\n") else "\n"
                new_rhs = f'{{\\"value\\":\\"{new_val}\\"}}'
                out_lines.append(f"{k}={new_rhs}{eol}")
                updated.append({"key": k, "old": old_rhs, "new": new_rhs})
                continue
        out_lines.append(ln)

    ini_path.write_text("".join(out_lines), encoding="utf-8")
    return {"ini_file": str(ini_path), "updated_keys": updated}


# Default language-aware disambiguation for Champagne vs Gold collisions
CHAMPAGNE_BY_LANG = {
    "en": "Champagne",
    "de": "Champagner",
    "it": "Champagne",
    "nl": "Champagne",
    "sv": "Champagne",
    "ja": "シャンパン",
    "fr": "Champagne",
    "es": "Champán",
    "pl": "Szampański",
    "tr": "Şampanya",
    "ar": "شامبين",
}


def build_collision_fix_plan(folder: Path) -> Dict[str, object]:
    """Scan all *FILLEDNEW*.xlsm files in `folder` and propose exact per-file + INI fixes."""
    plan_files: List[Dict[str, object]] = []
    ini_updates: Dict[str, str] = {}

    for fp in discover_fillednew_templates(folder):
        meta = parse_template(fp)
        lang_prefix = (meta["content_language"] or "en").split("_")[0].lower()
        file_sku_map: Dict[str, str] = {}
        file_details: List[Dict[str, object]] = []

        for fam in meta["families"]:
            if not fam["duplicate_color_size"]:
                continue
            psku = fam["parent_sku"]
            # Group colliding pairs by the second SKU's color token (keep first SKU intact to preserve existing listings!)
            second_skus = sorted(set(d["skus"][1] for d in fam["duplicate_color_size"]))
            first_skus = sorted(set(d["skus"][0] for d in fam["duplicate_color_size"]))
            orig_color = fam["duplicate_color_size"][0]["pair"][0]

            # Derive distinct replacement name from SKU token when possible (e.g. CHAMPAGNE -> Champagne / Champagner / シャンパン)
            if all("CHAMPAGNE" in s.upper() for s in second_skus):
                new_color = CHAMPAGNE_BY_LANG.get(lang_prefix, "Champagne")
            else:
                # Generic fallback: append SKU color token
                tok = second_skus[0].split("-")[1].title() if "-" in second_skus[0] else "Variant 2"
                new_color = tok

            # Verify new_color doesn't collide with any existing color in this family
            existing_lower = {k.lower() for k in fam["colors"].keys()}
            if new_color.lower() in existing_lower:
                new_color = f"{new_color} 2"

            for s in second_skus:
                file_sku_map[s] = new_color

            file_details.append({
                "parent_sku": psku,
                "colliding_color": orig_color,
                "kept_skus_sample": first_skus[:2],
                "renamed_skus_count": len(second_skus),
                "renamed_skus_sample": second_skus[:2],
                "new_color": new_color,
            })

            # Map to canonical filledTexts.ini key if this is P-CJNS3544450-5CM-HEELS Champagne doré
            if psku == "P-CJNS3544450-5CM-HEELS" and all("CHAMPAGNE" in s.upper() for s in second_skus):
                canon_map = {
                    "en": "COM_EN",
                    "de": "DE_DE",
                    "it": "IT_IT",
                    "nl": "NL_NL",
                    "sv": "SE_SE",
                    "ja": "JP_JP",
                }
                if lang_prefix in canon_map:
                    key = f"all_Amazon%20V02_{canon_map[lang_prefix]}_P-CJNS3544450-5CM-HEELS_Champagne%20dor%E9_color%231.value"
                    ini_updates[key] = new_color

        if file_sku_map:
            plan_files.append({
                "file": str(fp),
                "filename": fp.name,
                "content_language": meta["content_language"],
                "details": file_details,
                "sku_to_new_color": file_sku_map,
            })

    return {
        "folder": str(folder),
        "affected_file_count": len(plan_files),
        "files": plan_files,
        "ini_file": str(folder / "filledTexts.ini"),
        "ini_updates": ini_updates,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Detect and surgically fix duplicate (color, size) collisions")
    ap.add_argument("folder", type=Path)
    ap.add_argument("--apply", action="store_true", help="Apply fixes to .xlsm files and filledTexts.ini")
    ap.add_argument("--backup-dir", type=Path, default=None, help="Directory to store original file backups before patching")
    args = ap.parse_args()

    plan = build_collision_fix_plan(args.folder)
    if not args.apply:
        compact = {
            "folder": plan["folder"],
            "affected_file_count": plan["affected_file_count"],
            "files": [
                {k: v for k, v in f.items() if k != "sku_to_new_color"}
                for f in plan["files"]
            ],
            "ini_updates": plan["ini_updates"],
        }
        print(json.dumps(compact, ensure_ascii=False, indent=2))
        return 0

    results = {"patched_files": [], "ini_result": None}
    for f in plan["files"]:
        r = patch_xlsm_color_cells(Path(f["file"]), f["sku_to_new_color"], backup_dir=args.backup_dir)
        results["patched_files"].append(r)

    ini_path = Path(plan["ini_file"])
    if ini_path.exists() and plan["ini_updates"]:
        results["ini_result"] = patch_filled_texts_ini(ini_path, plan["ini_updates"], backup_dir=args.backup_dir)

    print(json.dumps(results, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
