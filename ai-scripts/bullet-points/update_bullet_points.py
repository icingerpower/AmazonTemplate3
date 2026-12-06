#!/usr/bin/env python3
"""
AI operational script to update bullet points for a SKU family across:
  1. Amazon SP-API Listings Items API (PATCH /attributes/bullet_point) for
     every size (and parent SKU) across all live marketplaces.
  2. The folder's QSettings AI cache (`bulletPoints.ini`).
  3. All filled Excel templates (`*FILLEDNEW*.xlsm` / `*.xlsx`) via surgical
     OOXML sharedStrings + worksheet cell patching (preserves drawings, media,
     styles, data validations, formulas, and macros 100% intact).

Usage examples:
  python3 ai-scripts/update_bullet_points.py --job ai-scripts/jobs/<job>.json --dry-run
  python3 ai-scripts/update_bullet_points.py --job ai-scripts/jobs/<job>.json --spapi --canary FR,BE,US,JP
  python3 ai-scripts/update_bullet_points.py --job ai-scripts/jobs/<job>.json --spapi
  python3 ai-scripts/update_bullet_points.py --job ai-scripts/jobs/<job>.json --cache --templates
  python3 ai-scripts/update_bullet_points.py --job ai-scripts/jobs/<job>.json --verify
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import re
import shutil
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
import zipfile
from typing import Dict, List, Optional, Tuple

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from spapi_auth import MARKETPLACES, SpApiClient, load_credentials

NS_MAIN = "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
NS_REL = "http://schemas.openxmlformats.org/officeDocument/2006/relationships"

# Map SP-API language_tag prefix / exact tag -> bulletPoints.ini language key
LANG_TAG_TO_BULLET_LANG = {
    "en_US": "EN",
    "en_GB": "EN",
    "en_IE": "EN",
    "en_CA": "EN",
    "en_AE": "EN",
    "en_SA": "EN",
    "ar_SA": "AR",
    "ar_AE": "AR",
    "de_DE": "DE",
    "es_ES": "ES",
    "es_MX": "ES",
    "fr_FR": "FR",
    "fr_BE": "FR",
    "fr_CA": "FR",
    "it_IT": "IT",
    "ja_JP": "JP",
    "nl_NL": "NL",
    "nl_BE": "NL",
    "pl_PL": "PL",
    "sv_SE": "SE",
    "tr_TR": "TR",
}

BULLET_LANG_TO_INI_COUNTRY = {
    "EN": ("COM", "EN"),
    "DE": ("DE", "DE"),
    "ES": ("ES", "ES"),
    "FR": ("FR", "FR"),
    "IT": ("IT", "IT"),
    "JP": ("JP", "JP"),
    "NL": ("NL", "NL"),
    "PL": ("PL", "PL"),
    "SE": ("SE", "SE"),
    "TR": ("TR", "TR"),
    "AR": ("SA", "AR"),
}


def validate_job(job: dict) -> None:
    for role in ("child_bullets", "parent_bullets"):
        for lang, bullets in job[role].items():
            if len(bullets) != 5:
                raise ValueError(f"{role}[{lang}] must have 5 bullets, got {len(bullets)}")
            for idx, b in enumerate(bullets, 1):
                if not b.strip():
                    raise ValueError(f"{role}[{lang}][{idx}] is empty")
                if len(b) > 700:
                    raise ValueError(f"{role}[{lang}][{idx}] exceeds 700 chars ({len(b)})")


def run_spapi_updates(
    job: dict,
    dry_run: bool,
    only_marketplaces: Optional[List[str]] = None,
    only_skus: Optional[List[str]] = None,
    delay_s: float = 0.35,
) -> Tuple[int, int, int]:
    """PATCH bullet_point on Amazon SP-API for target SKUs & marketplaces."""
    overrides = job.get("seller_id_overrides", {})
    creds = load_credentials(seller_id_overrides=overrides)
    client = SpApiClient(creds)

    parent_sku: str = job["parent_sku"]
    child_skus: List[str] = job["child_skus"]
    all_skus = [parent_sku] + child_skus
    if only_skus:
        all_skus = [s for s in all_skus if s in only_skus]

    mp_codes = only_marketplaces or job.get("marketplaces", list(MARKETPLACES.keys()))

    ok_count = 0
    skip_count = 0
    fail_count = 0

    for mp_code in mp_codes:
        if mp_code not in MARKETPLACES:
            print(f"[WARN] Unknown marketplace {mp_code}, skipping")
            continue
        mp_id, region, host, default_lang_tag = MARKETPLACES[mp_code]
        print(f"\n=== Marketplace {mp_code} ({mp_id}, region={region}) ===")

        # Probe first target SKU (or first child) to detect live productType & language_tag
        probe_sku = all_skus[0]
        r_probe = client.get_listing(mp_code, probe_sku, included_data="summaries,attributes")
        if r_probe.status_code == 400 and region == "JP" and "accountId" in r_probe.text:
            probed_sid = client.probe_account_seller_id(region, host)
            if probed_sid:
                print(f"  [INFO] Auto-resolved {region} sellerId -> {probed_sid}")
                client.creds.seller_ids[region] = probed_sid
                r_probe = client.get_listing(mp_code, probe_sku, included_data="summaries,attributes")

        if r_probe.status_code == 404:
            print(f"  [SKIP] {mp_code}: {probe_sku} not listed (HTTP 404)")
            skip_count += len(all_skus)
            continue
        if r_probe.status_code != 200:
            print(f"  [ERROR] {mp_code} probe failed for {probe_sku}: HTTP {r_probe.status_code} {r_probe.text[:250]}")
            fail_count += len(all_skus)
            continue

        probe_data = r_probe.json()
        sums = probe_data.get("summaries", [])
        product_type = sums[0].get("productType", "BOOT") if sums else "BOOT"
        existing_bps = probe_data.get("attributes", {}).get("bullet_point", [])
        live_lang_tag = (
            existing_bps[0].get("language_tag")
            if existing_bps and existing_bps[0].get("language_tag")
            else default_lang_tag
        )
        bullet_lang = LANG_TAG_TO_BULLET_LANG.get(live_lang_tag)
        if not bullet_lang:
            print(f"  [ERROR] Unmapped language_tag={live_lang_tag} on {mp_code}")
            fail_count += len(all_skus)
            continue

        print(f"  Detected productType={product_type}, live language_tag={live_lang_tag} -> bullet_lang={bullet_lang}")

        for sku in all_skus:
            is_parent = (sku == parent_sku)
            bullets = job["parent_bullets"][bullet_lang] if is_parent else job["child_bullets"][bullet_lang]
            role_label = "parent" if is_parent else "child"

            if dry_run:
                print(f"  [DRY-RUN] PATCH {mp_code} {sku} ({role_label}, pt={product_type}, lang={live_lang_tag})")
                ok_count += 1
                continue

            # Retry on HTTP 429 / 5xx with exponential backoff
            resp = None
            for attempt in range(4):
                resp = client.patch_bullet_points(mp_code, sku, product_type, bullets, live_lang_tag)
                if resp.status_code in (429, 500, 502, 503, 504):
                    wait = (2 ** attempt) * 1.5
                    print(f"  [RETRY] {mp_code} {sku} HTTP {resp.status_code}, sleeping {wait:.1f}s...")
                    time.sleep(wait)
                    continue
                break

            assert resp is not None
            if resp.status_code in (200, 202):
                body = resp.json()
                status = body.get("status", "")
                issues = body.get("issues", [])
                if status == "INVALID":
                    msgs = [f"{i.get('code')}: {i.get('message')}" for i in issues]
                    print(f"  [FAIL] {mp_code} {sku} ({role_label}) status=INVALID issues={msgs}")
                    fail_count += 1
                else:
                    print(f"  [OK]   {mp_code} {sku} ({role_label}) HTTP {resp.status_code} status={status} sub={body.get('submissionId', '')[:12]}")
                    ok_count += 1
            elif resp.status_code == 404:
                print(f"  [SKIP] {mp_code} {sku} ({role_label}) HTTP 404 (not listed)")
                skip_count += 1
            else:
                print(f"  [FAIL] {mp_code} {sku} ({role_label}) HTTP {resp.status_code}: {resp.text[:250]}")
                fail_count += 1

            time.sleep(delay_s)

    print(f"\nSP-API summary: ok={ok_count}, skipped={skip_count}, failed={fail_count}")
    return ok_count, skip_count, fail_count


def format_qsettings_ini_value(bullets: List[str]) -> str:
    """Format a JSON bullet_points string identically to Qt QSettings::IniFormat (UTF-8)."""
    inner_json = json.dumps({"bullet_points": bullets}, ensure_ascii=False, separators=(",", ":"))
    return json.dumps(inner_json, ensure_ascii=False)


def update_ai_cache(job: dict, dry_run: bool) -> int:
    """Update bulletPoints.ini in-place for parent + child keys across all 10 languages."""
    template_dir = job["template_dir"]
    ini_path = os.path.join(template_dir, "bulletPoints.ini")
    parent_sku = job["parent_sku"]
    variation_label = job["ini_variation_label"]  # e.g. "Blanc"

    replacements: Dict[str, str] = {}
    for lang, (cc, lcode) in BULLET_LANG_TO_INI_COUNTRY.items():
        if lang in job["child_bullets"]:
            k_child = f"all_Amazon%20V02_{cc}_{lcode}_{parent_sku}_{variation_label}_bullet_point%23%251.value"
            replacements[k_child] = format_qsettings_ini_value(job["child_bullets"][lang])
        if lang in job["parent_bullets"]:
            k_parent = f"all_Amazon%20V02_{cc}_{lcode}_{parent_sku}__bullet_point%23%251.value"
            replacements[k_parent] = format_qsettings_ini_value(job["parent_bullets"][lang])

    with open(ini_path, "r", encoding="utf-8") as f:
        lines = f.readlines()

    updated_keys = set()
    new_lines: List[str] = []
    for line in lines:
        if "=" in line:
            k, _ = line.split("=", 1)
            if k in replacements:
                new_lines.append(f"{k}={replacements[k]}\n")
                updated_keys.add(k)
                continue
        new_lines.append(line)

    missing = set(replacements.keys()) - updated_keys
    if missing:
        print(f"[WARN] Keys not found in bulletPoints.ini ({len(missing)}): {sorted(missing)}")

    if dry_run:
        print(f"[DRY-RUN] Would update {len(updated_keys)} keys in {ini_path}")
        return len(updated_keys)

    # Atomic write via temp file in same directory
    tmp_path = ini_path + ".tmp"
    with open(tmp_path, "w", encoding="utf-8", newline="\n") as f:
        f.writelines(new_lines)
    os.replace(tmp_path, ini_path)
    print(f"[OK] Updated {len(updated_keys)} keys in {ini_path}")
    return len(updated_keys)


def _col_letters(col_idx: int) -> str:
    """1-based column index -> Excel column letters (e.g. 46 -> AT)."""
    out = ""
    n = col_idx
    while n > 0:
        n, rem = divmod(n - 1, 26)
        out = chr(65 + rem) + out
    return out


def _col_idx_from_ref(cell_ref: str) -> int:
    m = re.match(r"([A-Z]+)", cell_ref)
    assert m
    val = 0
    for ch in m.group(1):
        val = val * 26 + (ord(ch) - 64)
    return val


def _xml_escape(text: str) -> str:
    return (
        text.replace("&", "&amp;")
        .replace("<", "&lt;")
        .replace(">", "&gt;")
    )


def patch_excel_file_surgically(
    xlsx_path: str,
    parent_sku: str,
    child_skus: List[str],
    child_bullets_by_lang: Dict[str, List[str]],
    parent_bullets_by_lang: Dict[str, List[str]],
    dry_run: bool,
) -> Tuple[bool, str]:
    """
    Surgically update bullet_point#1..#5 cells for parent_sku + child_skus inside
    an .xlsm/.xlsx ZIP archive by appending new <si> entries to xl/sharedStrings.xml
    and replacing only the <v> indices of the target cells in the template worksheet XML.
    Leaves all other sheets, styles, images, drawings, formulas, and VBA untouched.
    """
    target_skus = {parent_sku} | set(child_skus)

    with zipfile.ZipFile(xlsx_path, "r") as zin:
        wb_xml = ET.fromstring(zin.read("xl/workbook.xml"))
        rels_xml = ET.fromstring(zin.read("xl/_rels/workbook.xml.rels"))
        rel_map = {el.attrib["Id"]: el.attrib["Target"] for el in rels_xml}

        # Parse sharedStrings
        ss_bytes = zin.read("xl/sharedStrings.xml")
        ss_root = ET.fromstring(ss_bytes)
        shared_strings: List[str] = []
        for si in ss_root.findall(f"{{{NS_MAIN}}}si"):
            texts = [t.text or "" for t in si.iter(f"{{{NS_MAIN}}}t")]
            shared_strings.append("".join(texts))

        # Locate the template sheet containing bullet_point columns in row 5
        chosen_sheet_member = None
        chosen_sheet_name = None
        bp_cols: List[Tuple[int, str]] = []  # [(col_idx, header_str)] sorted by bullet #1..#5
        lang_tag: Optional[str] = None

        for sh in wb_xml.findall(f".//{{{NS_MAIN}}}sheet"):
            sname = sh.attrib["name"]
            rid = sh.attrib[f"{{{NS_REL}}}id"]
            target = rel_map[rid]
            member = target if target.startswith("xl/") else "xl/" + target.lstrip("/")
            if member not in zin.namelist():
                continue
            sheet_bytes = zin.read(member)
            # Quick check before XML parse: does it mention row 5?
            if b'r="5"' not in sheet_bytes:
                continue
            # Scan row 5 cells
            root = ET.fromstring(sheet_bytes)
            row5 = root.find(f".//{{{NS_MAIN}}}sheetData/{{{NS_MAIN}}}row[@r='5']")
            if row5 is None:
                continue
            found_bp_by_lang: Dict[str, List[Tuple[int, int, str]]] = {}
            for c in row5.findall(f"{{{NS_MAIN}}}c"):
                ctype = c.attrib.get("t", "")
                v_el = c.find(f"{{{NS_MAIN}}}v")
                if ctype == "s" and v_el is not None and v_el.text is not None:
                    hval = shared_strings[int(v_el.text)]
                else:
                    continue
                m = re.search(r"bullet_point\[.*?language_tag=([a-z]{2}_[A-Z]{2})\].*?#(\d+)\.value", hval)
                if m:
                    lt = m.group(1)
                    bnum = int(m.group(2))
                    cidx = _col_idx_from_ref(c.attrib["r"])
                    found_bp_by_lang.setdefault(lt, []).append((bnum, cidx, hval))
            # Pick a single language_tag that has >= 5 bullet columns so bilingual
            # sheets (e.g. en_AE + ar_AE, ar_SA + en_SA) never interleave #1..#5.
            chosen_lt = None
            for pref in ("en_AE", "ar_SA"):
                if len(found_bp_by_lang.get(pref, [])) >= 5:
                    chosen_lt = pref
                    break
            if not chosen_lt:
                for lt, cols_for_lt in found_bp_by_lang.items():
                    if len(cols_for_lt) >= 5:
                        chosen_lt = lt
                        break
            if chosen_lt:
                found_bp = found_bp_by_lang[chosen_lt]
                found_bp.sort(key=lambda x: x[0])
                bp_cols = [(cidx, hval) for _, cidx, hval in found_bp[:5]]
                lang_tag = chosen_lt
                chosen_sheet_member = member
                chosen_sheet_name = sname
                chosen_sheet_bytes = sheet_bytes
                break

        if not chosen_sheet_member or not lang_tag:
            return False, "no bullet_point header found"

        bullet_lang = LANG_TAG_TO_BULLET_LANG.get(lang_tag)
        if not bullet_lang:
            return False, f"unmapped language_tag={lang_tag}"

        parent_bullets = parent_bullets_by_lang[bullet_lang]
        child_bullets = child_bullets_by_lang[bullet_lang]

        # Find rows matching target_skus by scanning column A in chosen_sheet_bytes
        root = ET.fromstring(chosen_sheet_bytes)
        matched_rows: List[Tuple[int, str]] = []
        for row_el in root.findall(f".//{{{NS_MAIN}}}sheetData/{{{NS_MAIN}}}row"):
            rnum = int(row_el.attrib["r"])
            if rnum < 6:
                continue
            first_c = row_el.find(f"{{{NS_MAIN}}}c[@r='A{rnum}']")
            if first_c is None:
                continue
            if first_c.attrib.get("t") == "s":
                v_el = first_c.find(f"{{{NS_MAIN}}}v")
                if v_el is not None and v_el.text is not None:
                    sku = shared_strings[int(v_el.text)]
                    if sku in target_skus:
                        matched_rows.append((rnum, sku))

        if not matched_rows:
            return False, "0 matching SKU rows"

        if dry_run:
            return True, f"sheet={chosen_sheet_name} lang={lang_tag}->{bullet_lang} rows={len(matched_rows)}"

        # Append 10 new shared strings (5 parent + 5 child) to xl/sharedStrings.xml
        base_idx = len(shared_strings)
        parent_ss_indices = [base_idx + i for i in range(5)]
        child_ss_indices = [base_idx + 5 + i for i in range(5)]
        added_xml_chunks = []
        for text in parent_bullets + child_bullets:
            added_xml_chunks.append(f'<si><t xml:space="preserve">{_xml_escape(text)}</t></si>')
        added_xml = "".join(added_xml_chunks).encode("utf-8")

        ss_text = ss_bytes.decode("utf-8")
        # Update uniqueCount and count attributes on <sst ...> if present
        def bump_attr(xml_str: str, attr: str, delta: int) -> str:
            return re.sub(
                rf'({attr}=")(\d+)(")',
                lambda m: f'{m.group(1)}{int(m.group(2)) + delta}{m.group(3)}',
                xml_str,
                count=1,
            )

        ss_text = bump_attr(ss_text, "uniqueCount", 10)
        ss_text = bump_attr(ss_text, "count", len(matched_rows) * 5)
        close_tag = "</sst>"
        pos = ss_text.rfind(close_tag)
        if pos < 0:
            return False, "malformed sharedStrings.xml (no </sst>)"
        new_ss_bytes = (ss_text[:pos] + added_xml.decode("utf-8") + ss_text[pos:]).encode("utf-8")

        # Surgically replace the <c r="COLROW" ...><v>OLD</v></c> cells in chosen_sheet_bytes
        sheet_str = chosen_sheet_bytes.decode("utf-8")
        bp_col_letters = [_col_letters(cidx) for cidx, _ in bp_cols]

        replaced_cells = 0
        for rnum, sku in matched_rows:
            new_indices = parent_ss_indices if sku == parent_sku else child_ss_indices
            for col_let, new_ss_idx in zip(bp_col_letters, new_indices):
                cell_ref = f"{col_let}{rnum}"
                # Match existing cell element <c r="AT1256" ...><v>123</v></c> or self-closing <c r="AT1256" .../>
                pat = re.compile(
                    rf'(<c\b[^>]*\br="{cell_ref}"[^>]*)(?:>(.*?)</c>|/>)',
                    re.DOTALL,
                )
                m = pat.search(sheet_str)
                if not m:
                    return False, f"cell {cell_ref} not found in {chosen_sheet_member}"
                open_tag = m.group(1)
                # Ensure t="s" is set on open_tag
                if re.search(r'\bt="[^"]*"', open_tag):
                    open_tag = re.sub(r'\bt="[^"]*"', 't="s"', open_tag)
                else:
                    open_tag += ' t="s"'
                replacement = f"{open_tag}><v>{new_ss_idx}</v></c>"
                sheet_str = sheet_str[:m.start()] + replacement + sheet_str[m.end():]
                replaced_cells += 1

        new_sheet_bytes = sheet_str.encode("utf-8")

        # Rewrite zip atomically preserving compression and every untouched member
        tmp_fd, tmp_path = tempfile.mkstemp(dir=os.path.dirname(xlsx_path), suffix=".tmp")
        os.close(tmp_fd)
        try:
            with zipfile.ZipFile(tmp_path, "w") as zout:
                for item in zin.infolist():
                    if item.filename == "xl/sharedStrings.xml":
                        zout.writestr(item, new_ss_bytes)
                    elif item.filename == chosen_sheet_member:
                        zout.writestr(item, new_sheet_bytes)
                    else:
                        zout.writestr(item, zin.read(item.filename))
            # Preserve permissions
            shutil.copymode(xlsx_path, tmp_path)
            os.replace(tmp_path, xlsx_path)
        except Exception:
            if os.path.exists(tmp_path):
                os.unlink(tmp_path)
            raise

    return True, f"sheet={chosen_sheet_name} lang={lang_tag}->{bullet_lang} rows={len(matched_rows)} cells={replaced_cells}"


def update_templates(job: dict, dry_run: bool) -> Tuple[int, int]:
    template_dir = job["template_dir"]
    files = sorted(
        glob.glob(os.path.join(template_dir, "*FILLEDNEW*.xlsm"))
        + glob.glob(os.path.join(template_dir, "*FILLEDNEW*.xlsx"))
    )
    target_files = [
        p for p in files
        if "processing-summary" not in os.path.basename(p)
        and "(copie)" not in os.path.basename(p)
    ]

    ok = 0
    fail = 0
    for path in target_files:
        name = os.path.basename(path)
        success, info = patch_excel_file_surgically(
            path,
            job["parent_sku"],
            job["child_skus"],
            job["child_bullets"],
            job["parent_bullets"],
            dry_run=dry_run,
        )
        tag = "[DRY-RUN]" if dry_run else ("[OK]" if success else "[FAIL]")
        print(f"  {tag:9s} {name}: {info}")
        if success:
            ok += 1
        else:
            fail += 1
    print(f"Templates summary: ok={ok}, failed={fail}")
    return ok, fail


def verify_all(job: dict, sample_marketplaces: Optional[List[str]] = None) -> bool:
    """Verify SP-API read-back, bulletPoints.ini, and all FILLEDNEW Excel templates."""
    import openpyxl

    all_ok = True
    phrase_markers = job.get("verify_substrings", {})

    # 1. Verify bulletPoints.ini
    ini_path = os.path.join(job["template_dir"], "bulletPoints.ini")
    parent_sku = job["parent_sku"]
    var_label = job["ini_variation_label"]
    with open(ini_path, "r", encoding="utf-8") as f:
        ini_map = {}
        for line in f:
            if "=" in line:
                k, v = line.split("=", 1)
                ini_map[k] = v.strip()

    ini_ok = 0
    ini_expected = 0
    for lang, (cc, lcode) in BULLET_LANG_TO_INI_COUNTRY.items():
        if lang not in job["child_bullets"] and lang not in job["parent_bullets"]:
            continue
        for suffix, expected in (
            (f"{parent_sku}_{var_label}", job["child_bullets"].get(lang)),
            (f"{parent_sku}_", job["parent_bullets"].get(lang)),
        ):
            if expected is None:
                continue
            ini_expected += 1
            key = f"all_Amazon%20V02_{cc}_{lcode}_{suffix}_bullet_point%23%251.value"
            raw = ini_map.get(key)
            if not raw:
                print(f"[VERIFY FAIL] bulletPoints.ini missing {key}")
                all_ok = False
                continue
            parsed = json.loads(json.loads(raw))["bullet_points"]
            if parsed != expected:
                print(f"[VERIFY FAIL] bulletPoints.ini mismatch for {key}")
                all_ok = False
            else:
                ini_ok += 1
    print(f"[VERIFY] bulletPoints.ini: {ini_ok}/{ini_expected} keys exact match")

    # 2. Verify Excel templates via independent parser (openpyxl)
    files = sorted(
        glob.glob(os.path.join(job["template_dir"], "*FILLEDNEW*.xlsm"))
        + glob.glob(os.path.join(job["template_dir"], "*FILLEDNEW*.xlsx"))
    )
    target_files = [
        p for p in files
        if "processing-summary" not in os.path.basename(p)
        and "(copie)" not in os.path.basename(p)
    ]
    xls_ok = 0
    for path in target_files:
        wb = openpyxl.load_workbook(path, read_only=True, data_only=True)
        matched = False
        for sname in wb.sheetnames:
            ws = wb[sname]
            r5 = [ws.cell(5, c).value for c in range(1, 80)]
            bp_cols_by_lang: Dict[str, List[Tuple[int, int]]] = {}
            for c, val in enumerate(r5, 1):
                if isinstance(val, str):
                    m = re.search(r"bullet_point\[.*?language_tag=([a-z]{2}_[A-Z]{2})\].*?#(\d+)\.value", val)
                    if m:
                        bp_cols_by_lang.setdefault(m.group(1), []).append((int(m.group(2)), c))
            lang_tag = None
            for pref in ("en_AE", "ar_SA"):
                if len(bp_cols_by_lang.get(pref, [])) >= 5:
                    lang_tag = pref
                    break
            if not lang_tag:
                for lt, cols_for_lt in bp_cols_by_lang.items():
                    if len(cols_for_lt) >= 5:
                        lang_tag = lt
                        break
            if lang_tag:
                bp_cols = sorted(bp_cols_by_lang[lang_tag])
                cols = [c for _, c in bp_cols[:5]]
                blang = LANG_TAG_TO_BULLET_LANG[lang_tag]
                # Check parent row + first & last child row
                p_vals = [ws.cell(1255, c).value for c in cols]
                c1_vals = [ws.cell(1256, c).value for c in cols]
                c15_vals = [ws.cell(1270, c).value for c in cols]
                if (
                    p_vals == job["parent_bullets"][blang]
                    and c1_vals == job["child_bullets"][blang]
                    and c15_vals == job["child_bullets"][blang]
                ):
                    xls_ok += 1
                else:
                    print(f"[VERIFY FAIL] Excel mismatch in {os.path.basename(path)}")
                    all_ok = False
                matched = True
                break
        wb.close()
        if not matched:
            print(f"[VERIFY FAIL] No template sheet in {os.path.basename(path)}")
            all_ok = False
    print(f"[VERIFY] Excel templates: {xls_ok}/{len(target_files)} files exact match (via openpyxl)")

    # 3. Verify SP-API read-back across marketplaces
    overrides = job.get("seller_id_overrides", {})
    creds = load_credentials(seller_id_overrides=overrides)
    client = SpApiClient(creds)
    mps = sample_marketplaces or job.get("marketplaces", [])
    sp_ok = 0
    sp_skip = 0
    for mp_code in mps:
        _, region, host, _ = MARKETPLACES[mp_code]
        check_sku = job["child_skus"][0]
        r = client.get_listing(mp_code, check_sku, included_data="attributes,issues")
        if r.status_code == 400 and region == "JP" and "accountId" in r.text:
            sid = client.probe_account_seller_id(region, host)
            if sid:
                client.creds.seller_ids[region] = sid
                r = client.get_listing(mp_code, check_sku, included_data="attributes,issues")
        if r.status_code == 404:
            sp_skip += 1
            continue
        if r.status_code != 200:
            print(f"[VERIFY FAIL] SP-API {mp_code} {check_sku}: HTTP {r.status_code}")
            all_ok = False
            continue
        data = r.json()
        bps = data.get("attributes", {}).get("bullet_point", [])
        lt = bps[0].get("language_tag") if bps else ""
        blang = LANG_TAG_TO_BULLET_LANG.get(lt, "")
        vals = [b.get("value") for b in bps]
        expected = job["child_bullets"].get(blang, [])
        if vals == expected:
            sp_ok += 1
            print(f"  [VERIFY OK] SP-API {mp_code} ({lt}) {check_sku}: 5/5 bullets match live")
        else:
            marker = phrase_markers.get(blang, "")
            has_marker = any(marker in v for v in vals) if marker else False
            print(
                f"  [VERIFY WARN] SP-API {mp_code} ({lt}) {check_sku}: "
                f"exact={vals == expected} has_marker={has_marker} live_b1={vals[0][:80] if vals else ''}"
            )
            if not has_marker:
                all_ok = False
        time.sleep(0.2)
    print(f"[VERIFY] SP-API read-back: ok={sp_ok}, skipped(404)={sp_skip}")
    return all_ok


def main() -> int:
    ap = argparse.ArgumentParser(description="Update bullet points on SP-API, AI cache, and Excel templates")
    ap.add_argument("--job", required=True, help="Path to JSON job definition")
    ap.add_argument("--dry-run", action="store_true", help="Preview changes without writing")
    ap.add_argument("--spapi", action="store_true", help="Run SP-API PATCH updates")
    ap.add_argument("--canary", help="Comma-separated marketplace codes for canary SP-API run (1 child + parent)")
    ap.add_argument("--marketplaces", help="Comma-separated marketplace codes to restrict SP-API run")
    ap.add_argument("--skus", help="Comma-separated SKUs to restrict SP-API run")
    ap.add_argument("--cache", action="store_true", help="Update bulletPoints.ini AI cache")
    ap.add_argument("--templates", action="store_true", help="Update FILLEDNEW Excel templates")
    ap.add_argument("--verify", action="store_true", help="Verify SP-API, AI cache, and Excel templates")
    ap.add_argument("--delay", type=float, default=0.35, help="Delay between SP-API PATCH calls in seconds")
    args = ap.parse_args()

    with open(args.job, "r", encoding="utf-8") as f:
        job = json.load(f)
    validate_job(job)

    if not any([args.spapi, args.cache, args.templates, args.verify]):
        # Default dry-run previews everything
        args.spapi = args.cache = args.templates = True

    rc = 0
    if args.spapi:
        only_mps = None
        only_skus = None
        if args.canary:
            only_mps = [m.strip() for m in args.canary.split(",") if m.strip()]
            only_skus = [job["parent_sku"], job["child_skus"][0]]
        if args.marketplaces:
            only_mps = [m.strip() for m in args.marketplaces.split(",") if m.strip()]
        if args.skus:
            only_skus = [s.strip() for s in args.skus.split(",") if s.strip()]
        _, _, failed = run_spapi_updates(
            job, dry_run=args.dry_run, only_marketplaces=only_mps, only_skus=only_skus, delay_s=args.delay
        )
        if failed:
            rc = 1

    if args.cache:
        update_ai_cache(job, dry_run=args.dry_run)

    if args.templates:
        _, failed = update_templates(job, dry_run=args.dry_run)
        if failed:
            rc = 1

    if args.verify:
        mps = [m.strip() for m in args.marketplaces.split(",") if m.strip()] if args.marketplaces else None
        if not verify_all(job, sample_marketplaces=mps):
            rc = 1

    return rc


if __name__ == "__main__":
    sys.exit(main())
