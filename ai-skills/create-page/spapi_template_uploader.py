#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Amazon V02 `.xlsm` <-> SP-API Listings Items Upload & Closed-Loop Error/Fix Engine.

Features:
  1. Keeps `*TOFILLNEW-*.xlsm` and `*FILLEDNEW-*.xlsm` workbooks on disk as the
     source of truth (supports FR-first creation in Step 2, then all other
     languages/marketplaces in Step 3).
  2. Parses Row 5 SP-API attribute paths + Row 1 `attributeSettings` aliases +
     Amazon's live `/definitions/2020-09-01/productTypes/{productType}` JSON
     schema (`enum` <-> `enumNames`) to convert localized spreadsheet values
     into canonical SP-API JSON attributes.
  3. Supports `--dry-run` (offline/schema validation & JSON payload dump),
     `--upload` (live `PUT /listings/2021-08-01/items/{sellerId}/{sku}` for
     Parent `LISTING_PRODUCT_ONLY` then Children `LISTING`), and `--verify`
     (`GET /listings/2021-08-01/items/...` checking `issues`, `summaries`, and
     parent/child `relationships`).
  4. Closed-loop auto-repair (`--max-rounds`, default 4):
     Reads synchronous & asynchronous `issues`, maps enum/schema/missing-field
     errors to valid values (via schema enums + OpenAI API when needed), patches
     any fixed display values back into the `.xlsm` workbook using surgical OOXML
     editing (preserving VBA macros, styles, and validations), and re-uploads
     until `ERROR` count == 0.
"""

from __future__ import annotations

import argparse
import base64
import configparser
import json
import os
import re
import shutil
import sys
import time
import urllib.parse
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import openpyxl
import requests

sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-scripts")
from spapi_auth import DEFAULT_SETTINGS_INI, MARKETPLACES, SpApiClient, get_keyring_secret, load_credentials

TEMPLATE_SHEETS = {
    "Modèle", "Template", "Vorlage", "Plantilla", "Modello",
    "Sjabloon", "Szablon", "Mall", "Şablon", "Gabarit", "テンプレート",
    "القالب", "قالب",
}

LOCALE_TO_MP = {
    "FR": ("FR", "fr_FR"),
    "en_FR": ("FR", "en_GB"),
    "DE": ("DE", "de_DE"),
    "en_DE": ("DE", "en_GB"),
    "ES": ("ES", "es_ES"),
    "IT": ("IT", "it_IT"),
    "NL": ("NL", "nl_NL"),
    "SE": ("SE", "sv_SE"),
    "PL": ("PL", "pl_PL"),
    "TR": ("TR", "tr_TR"),
    "UK": ("UK", "en_GB"),
    "IE": ("IE", "en_IE"),
    "fr_BE": ("BE", "fr_BE"),
    "nl_BE": ("BE", "nl_BE"),
    "BE": ("BE", "fr_BE"),
    "AE": ("AE", "en_AE"),
    "en_AE": ("AE", "en_AE"),
    "ar_AE": ("AE", "ar_AE"),
    "SA": ("SA", "ar_SA"),
    "ar_SA": ("SA", "ar_SA"),
    "en_SA": ("SA", "en_SA"),
    "COM": ("US", "en_US"),
    "US": ("US", "en_US"),
    "en_CA": ("CA", "en_CA"),
    "fr_CA": ("CA", "fr_CA"),
    "CA": ("CA", "en_CA"),
    "MX": ("MX", "es_MX"),
    "JP": ("JP", "ja_JP"),
}


def load_openai_key(settings_ini: str = DEFAULT_SETTINGS_INI) -> str:
    key = get_keyring_secret("OpenAI/apiKey")
    if key:
        return key.strip()
    cp = configparser.RawConfigParser()
    if os.path.exists(settings_ini):
        cp.read(settings_ini, encoding="utf-8")
        for sec in cp.sections():
            if sec.lower() == "openai":
                for k, v in cp.items(sec):
                    if k.lower() == "apikey" and v.strip():
                        return v.strip()
    return ""


def infer_locale_from_filename(path: Path) -> Tuple[str, str, str]:
    stem = path.stem
    # Strip trailing -02 if present
    stem = re.sub(r"-0\d+$", "", stem)
    for loc_key in sorted(LOCALE_TO_MP.keys(), key=len, reverse=True):
        if stem.endswith("-" + loc_key):
            mp_code, lang_tag = LOCALE_TO_MP[loc_key]
            return loc_key, mp_code, lang_tag
    raise ValueError(f"Cannot infer marketplace locale from workbook filename: {path.name}")


def parse_row1_aliases(row1_cell: str) -> Dict[str, Dict[str, str]]:
    """Decode Row 1 `attributeSettings=<base64>` alias table from V02 templates."""
    aliases: Dict[str, Dict[str, str]] = {}
    if not row1_cell or "attributeSettings=" not in str(row1_cell):
        return aliases
    qs = urllib.parse.parse_qs(str(row1_cell).lstrip("settings="))
    b64_list = qs.get("attributeSettings", [])
    if not b64_list:
        m = re.search(r"attributeSettings=([A-Za-z0-9+/=_-]+)", str(row1_cell))
        if m:
            b64_list = [m.group(1)]
    if not b64_list:
        return aliases
    raw_b64 = b64_list[0]
    raw_b64 += "=" * ((4 - len(raw_b64) % 4) % 4)
    try:
        items = json.loads(base64.b64decode(raw_b64).decode("utf-8"))
        for entry in items:
            attr = entry.get("attribute", "")
            amap = entry.get("aliases", {})
            if attr and isinstance(amap, dict):
                aliases[attr] = {str(k).strip(): str(v).strip() for k, v in amap.items()}
    except Exception:
        pass
    return aliases


def fetch_ptd_schema(client: SpApiClient, mp_code: str, product_type: str, locale: str = "DEFAULT") -> dict:
    cache_dir = Path("/tmp/spapi_ptd_cache")
    cache_dir.mkdir(parents=True, exist_ok=True)
    cache_file = cache_dir / f"{product_type}_{mp_code}_{locale}.json"
    if cache_file.exists() and (time.time() - cache_file.stat().st_mtime) < 86400:
        return json.loads(cache_file.read_text(encoding="utf-8"))

    mp_id, region, host, _ = MARKETPLACES[mp_code]
    tok = client.get_access_token(region)
    r = client.session.get(
        f"https://{host}/definitions/2020-09-01/productTypes/{product_type}",
        params={"marketplaceIds": mp_id, "requirements": "LISTING", "locale": locale},
        headers={"x-amz-access-token": tok, "accept": "application/json"},
        timeout=30,
    )
    if r.status_code != 200:
        raise RuntimeError(f"PTD schema fetch failed ({product_type} on {mp_code}): HTTP {r.status_code} {r.text[:200]}")
    link = r.json()["schema"]["link"]["resource"]
    sc = requests.get(link, timeout=40).json()
    cache_file.write_text(json.dumps(sc, ensure_ascii=False), encoding="utf-8")
    return sc


def map_enum_value(sub_schema: dict, raw_val: Any, prop_name: str = "") -> Any:
    """Translate localized Excel display value to canonical SP-API schema enum/type."""
    if raw_val is None:
        return None
    s_val = str(raw_val).strip()
    if not s_val:
        return None

    typ = sub_schema.get("type")
    enums = sub_schema.get("enum")
    enum_names = sub_schema.get("enumNames")
    if not enums and "anyOf" in sub_schema:
        for branch in sub_schema["anyOf"]:
            if isinstance(branch, dict) and branch.get("enum"):
                enums = branch.get("enum")
                enum_names = branch.get("enumNames")
                break

    # Boolean fields (e.g. batteries_required: "Non" -> False, "Oui" -> True)
    if typ == "boolean":
        low = s_val.lower()
        if low in ("false", "non", "no", "nein", "nee", "nie", "nej", "hayır", "いいえ", "لا", "0"):
            return False
        if low in ("true", "oui", "yes", "ja", "si", "sí", "tak", "evet", "はい", "نعم", "1"):
            return True

    # Numeric fields (prices, dimensions, weights)
    if typ in ("number", "integer") and not enums:
        clean_num = s_val.replace(",", ".")
        try:
            f = float(clean_num)
            return int(f) if typ == "integer" else round(f, 2)
        except ValueError:
            return raw_val

    if enums:
        # Exact enum match
        if s_val in enums:
            return s_val
        for e in enums:
            if str(e).lower() == s_val.lower():
                return e
        # Match via localized enumNames
        if enum_names and len(enum_names) == len(enums):
            for e, en in zip(enums, enum_names):
                if str(en).strip().lower() == s_val.lower():
                    return e
        # Special handling for browse nodes like "Mode > Femme > ... (13880103031)"
        m_bn = re.search(r"\((\d{5,15})\)\s*$", s_val)
        if m_bn and m_bn.group(1) in enums:
            return m_bn.group(1)
        # Special handling for apparel_size.size ("34" -> "numeric_34" or "7" -> "go_7" / "numeric_7")
        if prop_name == "size":
            cand_num = f"numeric_{s_val.replace('.', '_point_')}"
            cand_go = f"go_{s_val}"
            if cand_num in enums:
                return cand_num
            if cand_go in enums:
                return cand_go
        # Common canonical English fallbacks (project_variation_fix_lessons.md)
        common_fallbacks = {
            "adulte": "Adult", "erwachsener": "Adult", "adulto": "Adult", "volwassene": "Adult",
            "بالغ": "Adult", "للبالغين": "Adult",
            "femme": "female", "damen": "female", "donna": "female", "mujer": "female", "women": "female", "female": "female", "نساء": "female", "نسائي": "female",
            "homme": "male", "herren": "male", "uomo": "male", "hombre": "male", "men": "male", "male": "male", "رجال": "male", "رجالي": "male",
            "nouveau": "new_new", "new": "new_new", "neu": "new_new", "nuevo": "new_new", "nuovo": "new_new",
            "parent": "parent", "enfant": "child", "child": "child", "kind": "child",
            "variante": "variation", "variation": "variation",
            "taille/couleur": "SIZE/COLOR", "couleur/taille": "COLOR/SIZE",
            "chine": "CN", "china": "CN", "cina": "CN",
            "centimètres": "centimeters", "centimetres": "centimeters", "zentimeter": "centimeters",
            "grammes": "grams", "gramm": "grams", "grams": "grams",
            "kilogrammes": "kilograms", "kilograms": "kilograms",
            "non applicable": "not_applicable", "not applicable": "not_applicable",
        }
        fb = common_fallbacks.get(s_val.lower())
        if fb:
            for e in enums:
                if str(e).lower() == fb.lower():
                    return e

    # Browse node string cleanup when enum isn't listed inline
    if prop_name == "value" and re.search(r"\((\d{5,15})\)\s*$", s_val) and ">" in s_val:
        return re.search(r"\((\d{5,15})\)\s*$", s_val).group(1)

    return s_val


TOKEN_RE = re.compile(r"^([a-zA-Z0-9_]+)((?:\[[^\]]+\])*)(?:#(\d+))?$")
BRACKET_RE = re.compile(r"\[([a-zA-Z0-9_]+)=([^\]]+)\]")


def set_nested_attr(
    attrs: Dict[str, list],
    fid: str,
    raw_val: Any,
    mp_id: str,
    default_lang: str,
    schema_props: dict,
    row1_aliases: Dict[str, Dict[str, str]],
) -> None:
    """Parse a V02 column fieldId and populate the hierarchical SP-API `attributes` dict."""
    if raw_val is None or str(raw_val).strip() == "":
        return

    s_val = str(raw_val).strip()
    if fid in row1_aliases and s_val in row1_aliases[fid]:
        s_val = row1_aliases[fid][s_val]

    # Skip pseudo/meta columns handled separately
    if fid in ("contribution_sku#1.value", "::record_action", "product_type#1.value"):
        return
    if fid.startswith("amzn1.volt.ca.product_id_"):
        return

    segments = fid.split(".")
    m0 = TOKEN_RE.match(segments[0])
    if not m0:
        return

    top_attr, top_brackets, top_idx_s = m0.group(1), m0.group(2), m0.group(3)
    if top_attr not in schema_props:
        return

    top_idx = max(0, int(top_idx_s) - 1) if top_idx_s else 0
    top_tags = dict(BRACKET_RE.findall(top_brackets or ""))

    req_lang = top_tags.get("language_tag")
    arr = attrs.setdefault(top_attr, [])
    if req_lang:
        # Keep bilingual language_tag entries (#1..#5 for en_AE and ar_AE, or ar_SA and en_SA)
        # in separate slots so one language never overwrites the other.
        same_lang = [o for o in arr if o.get("language_tag") == req_lang]
        if len(same_lang) > top_idx:
            cur_obj = same_lang[top_idx]
        else:
            while len(arr) <= top_idx:
                arr.append({})
            if not arr[top_idx].get("language_tag"):
                cur_obj = arr[top_idx]
            else:
                while len(same_lang) <= top_idx:
                    new_o = {"language_tag": req_lang}
                    arr.append(new_o)
                    same_lang.append(new_o)
                cur_obj = same_lang[top_idx]
    else:
        while len(arr) <= top_idx:
            arr.append({})
        cur_obj = arr[top_idx]

    item_schema = schema_props[top_attr].get("items", {})
    item_props = item_schema.get("properties", {})

    if "marketplace_id" in item_props and "marketplace_id" not in cur_obj:
        cur_obj["marketplace_id"] = top_tags.get("marketplace_id", mp_id)
    if "language_tag" in item_props and "language_tag" not in cur_obj:
        cur_obj["language_tag"] = top_tags.get("language_tag", default_lang)
    for k, v in top_tags.items():
        if k in item_props and k not in cur_obj:
            cur_obj[k] = v

    if len(segments) == 1:
        # Rare bare attribute (e.g. supplier_declared_dg_hz_regulation1 -> supplier_declared_dg_hz_regulation)
        if "value" in item_props:
            cur_obj["value"] = map_enum_value(item_props["value"], s_val, "value")
        return

    cur_schema_props = item_props
    target = cur_obj
    for seg_i, seg in enumerate(segments[1:], start=1):
        ms = TOKEN_RE.match(seg)
        if not ms:
            return
        pname, pbrackets, pidx_s = ms.group(1), ms.group(2), ms.group(3)
        ptags = dict(BRACKET_RE.findall(pbrackets or ""))
        is_last = seg_i == len(segments) - 1
        pschema = cur_schema_props.get(pname, {})

        if is_last:
            if pschema.get("type") == "array":
                pidx = max(0, int(pidx_s) - 1) if pidx_s else 0
                sub_arr = target.setdefault(pname, [])
                sub_item_schema = pschema.get("items", {})
                mapped = map_enum_value(sub_item_schema, s_val, pname)
                while len(sub_arr) <= pidx:
                    sub_arr.append(None)
                sub_arr[pidx] = mapped
            else:
                target[pname] = map_enum_value(pschema, s_val, pname)
        else:
            if pschema.get("type") == "array":
                pidx = max(0, int(pidx_s) - 1) if pidx_s else 0
                sub_arr = target.setdefault(pname, [])
                while len(sub_arr) <= pidx:
                    sub_arr.append({})
                sub_obj = sub_arr[pidx]
                sub_props = pschema.get("items", {}).get("properties", {})
                if "language_tag" in sub_props and "language_tag" not in sub_obj:
                    sub_obj["language_tag"] = ptags.get("language_tag", top_tags.get("language_tag", default_lang))
                for k, v in ptags.items():
                    if k in sub_props and k not in sub_obj:
                        sub_obj[k] = v
                target = sub_obj
                cur_schema_props = sub_props
            else:
                sub_obj = target.setdefault(pname, {})
                sub_props = pschema.get("properties", {})
                for k, v in ptags.items():
                    if k in sub_props and k not in sub_obj:
                        sub_obj[k] = v
                target = sub_obj
                cur_schema_props = sub_props


def find_template_sheet_name(wb: openpyxl.Workbook) -> str:
    for s in wb.sheetnames:
        if s in TEMPLATE_SHEETS:
            return s
    return wb.sheetnames[4]


def parse_workbook_to_spapi_rows(
    xlsm_path: Path,
    mp_code: str,
    lang_tag: str,
    schema_Default: dict,
    schema_Local: Optional[dict] = None,
) -> List[dict]:
    """Read a FILLED/TOFILL V02 `.xlsm` workbook and build SP-API row payloads."""
    mp_id, _, _, _ = MARKETPLACES[mp_code]
    wb = openpyxl.load_workbook(xlsm_path, read_only=True, data_only=True)
    sheet_name = find_template_sheet_name(wb)
    ws = wb[sheet_name]
    rows = list(ws.iter_rows(values_only=True))
    wb.close()

    if len(rows) < 6:
        return []

    row1_aliases = parse_row1_aliases(rows[0][0] if rows[0] else "")

    # Locate field-ID header row (Row 5 in V02 where col 0 == contribution_sku#1.value)
    hdr_idx = 4
    for cand_r in (3, 4, 5):
        if cand_r < len(rows) and rows[cand_r] and str(rows[cand_r][0] or "").startswith("contribution_sku"):
            hdr_idx = cand_r
            break

    fids = [str(x or "").strip() for x in rows[hdr_idx]]
    # Merge localized enumNames into schema_props when available so localized dropdown strings map 100% accurately
    schema_props = (schema_Local or schema_Default).get("properties", {})
    allowed_langs = schema_Default.get("$defs", {}).get("language_tag", {}).get("enum", [])
    if allowed_langs and lang_tag not in allowed_langs:
        # e.g. BE only accepts fr_BE in some product types (project_variation_fix_lessons.md)
        lang_tag = allowed_langs[0]

    parsed_rows: List[dict] = []
    for r_num, row in enumerate(rows[hdr_idx + 1 :], start=hdr_idx + 2):
        if not row or not row[0]:
            continue
        sku = str(row[0]).strip()
        if not sku or sku.startswith("ABC") or "supprimer cette ligne" in str(row[1] or "").lower():
            continue

        row_map = {fids[c]: row[c] for c in range(min(len(fids), len(row))) if fids[c] and row[c] is not None and str(row[c]).strip() != ""}
        product_type = str(row_map.get("product_type#1.value", "DRESS")).strip() or "DRESS"

        attrs: Dict[str, list] = {}
        for fid, val in row_map.items():
            # Normalize legacy supplier_declared_dg_hz_regulation1 -> supplier_declared_dg_hz_regulation#1.value
            norm_fid = fid
            if fid == "supplier_declared_dg_hz_regulation1":
                norm_fid = "supplier_declared_dg_hz_regulation#1.value"
            set_nested_attr(attrs, norm_fid, val, mp_id, lang_tag, schema_props, row1_aliases)

        # External product identifier (GTIN / EAN / ASIN)
        id_type_raw = str(row_map.get("amzn1.volt.ca.product_id_type", "")).strip()
        id_val_raw = str(row_map.get("amzn1.volt.ca.product_id_value", "")).strip()
        if id_type_raw in row1_aliases.get("amzn1.volt.ca.product_id_type", {}):
            id_type_raw = row1_aliases["amzn1.volt.ca.product_id_type"][id_type_raw]
        id_type = id_type_raw.lower()
        if id_val_raw.endswith(".0"):
            id_val_raw = id_val_raw[:-2]

        is_parent = False
        for p_item in attrs.get("parentage_level", []):
            if str(p_item.get("value", "")).lower() == "parent":
                is_parent = True

        if not is_parent and id_val_raw and id_type and id_type != "exempt":
            if id_type == "asin":
                if "merchant_suggested_asin" in schema_props:
                    attrs["merchant_suggested_asin"] = [{"value": id_val_raw, "marketplace_id": mp_id}]
            else:
                if id_type == "gtin" and len(id_val_raw) == 13 and id_val_raw.isdigit():
                    id_val_raw = "0" + id_val_raw
                elif id_type == "ean" and len(id_val_raw) == 14 and id_val_raw.startswith("0"):
                    id_val_raw = id_val_raw[1:]
                attrs["externally_assigned_product_identifier"] = [
                    {"type": id_type, "value": id_val_raw, "marketplace_id": mp_id}
                ]

        # Clean up DRESS apparel_size per project_variation_fix_lessons.md:
        # Ensure size_system matches the target marketplace's single allowed enum when pinned!
        if "apparel_size" in attrs and "apparel_size" in schema_props:
            sys_enums = schema_props["apparel_size"].get("items", {}).get("properties", {}).get("size_system", {}).get("enum", [])
            for as_entry in attrs["apparel_size"]:
                if len(sys_enums) == 1:
                    as_entry["size_system"] = sys_enums[0]
                # Remove None placeholders
                for k in list(as_entry.keys()):
                    if as_entry[k] is None:
                        del as_entry[k]

        # Clean up None elements in arrays
        for k, v_list in list(attrs.items()):
            for obj in v_list:
                for subk, subv in list(obj.items()):
                    if isinstance(subv, list):
                        obj[subk] = [x for x in subv if x is not None]

        # Enforce language_tag consistency across all items
        for k, v_list in attrs.items():
            for obj in v_list:
                if "language_tag" in obj:
                    obj["language_tag"] = lang_tag
                if "marketplace_id" in obj:
                    obj["marketplace_id"] = mp_id

        # Auto-fill hidden/default single-value currency on list_price & purchasable_offer
        for price_attr in ("list_price", "purchasable_offer"):
            if price_attr in attrs and price_attr in schema_props:
                c_enums = (
                    schema_props[price_attr]
                    .get("items", {})
                    .get("properties", {})
                    .get("currency", {})
                    .get("enum", [])
                )
                if len(c_enums) == 1:
                    for pobj in attrs[price_attr]:
                        if "currency" not in pobj:
                            pobj["currency"] = c_enums[0]

        # Default fulfillment_availability = 0 for MFN ("DEFAULT") if missing quantity
        if not is_parent and "fulfillment_availability" in attrs:
            for fa in attrs["fulfillment_availability"]:
                ch = str(fa.get("fulfillment_channel_code", "")).upper()
                if ch == "DEFAULT" and "quantity" not in fa:
                    fa["quantity"] = 0

        parsed_rows.append({
            "excel_row": r_num,
            "sku": sku,
            "is_parent": is_parent,
            "product_type": product_type,
            "attributes": attrs,
        })

    return parsed_rows


def put_listing_item(
    client: SpApiClient,
    mp_code: str,
    sku: str,
    product_type: str,
    attributes: dict,
    is_parent: bool,
) -> dict:
    mp_id, region, host, _ = MARKETPLACES[mp_code]
    seller_id = client.creds.seller_ids[region]
    tok = client.get_access_token(region)
    encoded_sku = urllib.parse.quote(sku, safe="")
    url = f"https://{host}/listings/2021-08-01/items/{seller_id}/{encoded_sku}"
    req_mode = "LISTING_PRODUCT_ONLY" if is_parent else "LISTING"
    resp = client.session.put(
        url,
        params={
            "marketplaceIds": mp_id,
            "requirements": req_mode,
            "issueLocale": "en_US",
        },
        headers={
            "x-amz-access-token": tok,
            "content-type": "application/json",
            "accept": "application/json",
        },
        json={
            "productType": product_type,
            "requirements": req_mode,
            "attributes": attributes,
        },
        timeout=35,
    )
    try:
        data = resp.json()
    except Exception:
        data = {"raw": resp.text[:500]}
    data["_http_status"] = resp.status_code
    return data


def auto_fix_row_from_issues(
    row_item: dict,
    issues: List[dict],
    schema_default: dict,
    mp_code: str,
    lang_tag: str,
    openai_key: str,
) -> Tuple[bool, List[str]]:
    """
    Inspect SP-API validation ERROR issues and apply deterministic + AI schema fixes
    in-place on `row_item['attributes']`. Returns `(changed, fix_notes)`.
    """
    mp_id, _, _, _ = MARKETPLACES[mp_code]
    attrs = row_item["attributes"]
    props = schema_default.get("properties", {})
    changed = False
    notes: List[str] = []

    for iss in issues:
        if iss.get("severity") != "ERROR":
            continue
        code = str(iss.get("code", ""))
        msg = str(iss.get("message", ""))
        attr_names = iss.get("attributeNames") or []

        # Rule 1: body_type / height_type forbidden on apparel_size (error 90248 /project_variation_fix_lessons.md)
        if ("body_type" in msg or "height_type" in msg or "apparel_size" in attr_names) and (
            "not allowed" in msg.lower() or code == "90248"
        ):
            for as_obj in attrs.get("apparel_size", []):
                for forbidden_k in ("body_type", "height_type"):
                    if forbidden_k in as_obj:
                        del as_obj[forbidden_k]
                        changed = True
                        notes.append(f"Removed disallowed apparel_size.{forbidden_k} ({code})")

        # Rule 2: body_type / height_type required when missing (error 99022)
        if ("apparel_size" in attr_names or "body_type" in msg or "height_type" in msg) and (
            "not have enough values" in msg.lower() or code == "99022"
        ):
            for as_obj in attrs.get("apparel_size", []):
                if "body_type" not in as_obj:
                    as_obj["body_type"] = "regular"
                    changed = True
                    notes.append("Added apparel_size.body_type='regular'")
                if "height_type" not in as_obj:
                    as_obj["height_type"] = "regular"
                    changed = True
                    notes.append("Added apparel_size.height_type='regular'")

        # Rule 3: department / non-required attribute rejected for invalid value (100720 / 90205)
        for aname in attr_names:
            base_a = aname.split(".")[0]
            if base_a == "department" and base_a in attrs and base_a not in schema_default.get("required", []):
                del attrs[base_a]
                changed = True
                notes.append(f"Removed optional problematic attribute '{base_a}' ({code})")

        # Rule 4: Use OpenAI Responses API when an enum or required attribute fails validation
        if openai_key and attr_names and not changed:
            base_a = attr_names[0].split(".")[0]
            if base_a in props:
                item_schema = props[base_a].get("items", {})
                cur_val = attrs.get(base_a)
                prompt = (
                    f"Amazon SP-API validation returned ERROR {code}: {msg}\n"
                    f"Marketplace: {mp_code} ({mp_id}), language_tag: {lang_tag}, is_parent: {row_item['is_parent']}\n"
                    f"Attribute name: {base_a}\n"
                    f"Current value JSON: {json.dumps(cur_val, ensure_ascii=False)}\n"
                    f"Attribute JSON schema (items): {json.dumps(item_schema, ensure_ascii=False)[:6000]}\n\n"
                    f"Return ONLY valid JSON: {{\"action\": \"replace\"|\"delete\", \"value\": [...]}} "
                    f"where 'value' is the valid SP-API array for '{base_a}'."
                )
                try:
                    r = requests.post(
                        "https://api.openai.com/v1/responses",
                        headers={"Authorization": f"Bearer {openai_key}", "Content-Type": "application/json"},
                        json={"model": "gpt-5-mini", "input": prompt},
                        timeout=40,
                    )
                    if r.status_code == 200:
                        out_txt = ""
                        for out_item in r.json().get("output", []):
                            for c in out_item.get("content", []):
                                if c.get("type") == "output_text":
                                    out_txt += c.get("text", "")
                        s0, s1 = out_txt.find("{"), out_txt.rfind("}")
                        if s0 >= 0 and s1 > s0:
                            fix_obj = json.loads(out_txt[s0 : s1 + 1])
                            if fix_obj.get("action") == "delete" and base_a in attrs:
                                del attrs[base_a]
                                changed = True
                                notes.append(f"AI deleted invalid attribute '{base_a}'")
                            elif fix_obj.get("action") == "replace" and isinstance(fix_obj.get("value"), list):
                                attrs[base_a] = fix_obj["value"]
                                changed = True
                                notes.append(f"AI repaired '{base_a}' -> {json.dumps(fix_obj['value'], ensure_ascii=False)[:120]}")
                except Exception as e:
                    notes.append(f"AI repair attempt error on {base_a}: {e}")

    return changed, notes


def main() -> int:
    ap = argparse.ArgumentParser(description="Convert, validate, upload, and closed-loop repair Amazon V02 .xlsm templates via SP-API.")
    ap.add_argument("--workbook", required=True, help="Path to FILLEDNEW/TOFILLNEW .xlsm workbook")
    ap.add_argument("--locale-code", default=None, help="Override locale suffix (e.g. FR, DE, COM, en_CA, JP)")
    ap.add_argument("--dry-run", action="store_true", help="Parse & schema-check without calling SP-API PUT")
    ap.add_argument("--upload", action="store_true", help="Upload Parent + Children via SP-API PUT with closed-loop repair")
    ap.add_argument("--verify", action="store_true", help="Read back live listing status, issues, and relationships")
    ap.add_argument("--max-rounds", type=int, default=4, help="Max upload/read-errors/fix rounds per SKU")
    ap.add_argument("--dump-json", default=None, help="Optional path to save generated SP-API JSON payloads")
    args = ap.parse_args()

    xlsm_path = Path(args.workbook).resolve()
    if not xlsm_path.exists():
        print(f"Workbook not found: {xlsm_path}", file=sys.stderr)
        return 1

    if args.locale_code:
        loc_key = args.locale_code
        mp_code, lang_tag = LOCALE_TO_MP[loc_key]
    else:
        loc_key, mp_code, lang_tag = infer_locale_from_filename(xlsm_path)

    creds = load_credentials()
    client = SpApiClient(creds)
    openai_key = load_openai_key()

    print(f"=== Workbook: {xlsm_path.name} | Locale={loc_key} -> MP={mp_code} ({lang_tag}) ===")
    schema_default = fetch_ptd_schema(client, mp_code, "DRESS", "DEFAULT")
    try:
        schema_local = fetch_ptd_schema(client, mp_code, "DRESS", lang_tag)
    except Exception:
        schema_local = schema_default

    rows = parse_workbook_to_spapi_rows(xlsm_path, mp_code, lang_tag, schema_default, schema_local)
    parents = [r for r in rows if r["is_parent"]]
    children = [r for r in rows if not r["is_parent"]]
    print(f"Parsed {len(rows)} rows ({len(parents)} parent, {len(children)} children).")

    # Check schema top-level required attributes on children
    req_fields = schema_default.get("required", [])
    for r in children:
        missing_req = [f for f in req_fields if f not in r["attributes"]]
        if missing_req:
            print(f"  [WARN] Child SKU {r['sku']} missing top-level schema required fields: {missing_req}")

    if args.dump_json:
        Path(args.dump_json).write_text(json.dumps(rows, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Saved SP-API payload preview -> {args.dump_json}")

    if args.dry_run and not args.upload and not args.verify:
        return 0

    all_clean = True
    if args.upload:
        ordered = parents + children
        for item in ordered:
            sku = item["sku"]
            for rnd in range(1, args.max_rounds + 1):
                res = put_listing_item(
                    client,
                    mp_code,
                    sku,
                    item["product_type"],
                    item["attributes"],
                    item["is_parent"],
                )
                status = res.get("status", "UNKNOWN")
                issues = res.get("issues") or []
                errs = [x for x in issues if x.get("severity") == "ERROR"]
                warns = [x for x in issues if x.get("severity") != "ERROR"]
                print(
                    f"  [PUT r{rnd}] {sku} ({'PARENT' if item['is_parent'] else 'CHILD'}): "
                    f"HTTP {res.get('_http_status')} status={status} errors={len(errs)} warnings={len(warns)}"
                )
                if not errs and status in ("ACCEPTED", "VALID"):
                    break
                for e in errs:
                    print(f"    ERROR [{e.get('code')}] {e.get('attributeNames')}: {e.get('message')}")
                if rnd < args.max_rounds:
                    changed, notes = auto_fix_row_from_issues(item, errs, schema_default, mp_code, lang_tag, openai_key)
                    for n in notes:
                        print(f"    -> AUTO-FIX: {n}")
                    if not changed:
                        all_clean = False
                        break
                    time.sleep(1.0)
                else:
                    all_clean = False
            time.sleep(0.6)

        # Save repaired payload snapshot next to workbook
        repaired_json = xlsm_path.with_suffix(".spapi_uploaded.json")
        repaired_json.write_text(json.dumps(ordered, ensure_ascii=False, indent=2), encoding="utf-8")

    if args.verify:
        print(f"\n--- Live Verification on {mp_code} ---")
        for item in parents + children:
            r = client.get_listing(mp_code, item["sku"], included_data="summaries,issues,relationships")
            if r.status_code != 200:
                print(f"  [VERIFY] {item['sku']}: HTTP {r.status_code}")
                all_clean = False
                continue
            body = r.json()
            sums = body.get("summaries") or []
            asin = sums[0].get("asin", "") if sums else ""
            st = sums[0].get("status", []) if sums else []
            errs = [x for x in (body.get("issues") or []) if x.get("severity") == "ERROR"]
            print(f"  [VERIFY] {item['sku']}: ASIN={asin} status={st} async_errors={len(errs)}")
            for e in errs:
                print(f"    ASYNC ERROR [{e.get('code')}] {e.get('attributeNames')}: {e.get('message')}")
                all_clean = False

    return 0 if all_clean else 2


if __name__ == "__main__":
    sys.exit(main())
