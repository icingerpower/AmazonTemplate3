#!/usr/bin/env python3
"""
Schema-driven SP-API JSON payload compiler for Amazon UAE (AE) and Saudi Arabia (SA).

Reads `source_family.json` + `translations_mena.json` + live AE/SA Product Type
Definitions JSON schema + `browse_nodes.json`, and builds atomic bilingual
(`ar_AE` + `en_AE`) Listings Items API payloads with:
  - FBA-only (`fulfillment_channel_code = "AMAZON_EU"`)
  - USD-pegged AED / SAR pricing (rounded to .99, matching FillerPrice.cpp)
  - GTIN + `merchant_suggested_asin` on children only (preserves global ASIN & reviews)
  - Live schema-pinned composite sizes (`apparel_size`, `shapewear_size`, `footwear_size`)
  - Live `m.media-amazon.com` CDN image URLs
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import requests

sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-scripts")
from spapi_auth import MARKETPLACES, SpApiClient, load_credentials

SKILL_DIR = Path(__file__).resolve().parent
SCHEMAS_DIR = SKILL_DIR / "schemas"
BROWSE_NODES_PATH = SKILL_DIR / "browse_nodes.json"

# USD-pegged EUR -> AED / SAR rates matching AmazonTemplate3Lib/fillers/FillerPrice.cpp
EUR_TO_RATE = {
    "AE": 3.9920,  # 1.087 * 3.6725
    "SA": 4.0763,  # 1.087 * 3.75
}
MP_CURRENCY = {
    "AE": "AED",
    "SA": "SAR",
}


def convert_eur_price(eur_price: float, mp_code: str, multiplier: float = 1.0) -> float:
    """Convert EUR price to AED/SAR rounded to .99 (matching FillerPrice.cpp)."""
    raw = eur_price * EUR_TO_RATE[mp_code] * multiplier
    whole = math.floor(raw)
    return round(whole + 0.99, 2)


def fetch_ptd_schema(
    client: SpApiClient,
    mp_code: str,
    product_type: str,
    locale: str = "DEFAULT",
    force_refresh: bool = False,
) -> dict:
    SCHEMAS_DIR.mkdir(parents=True, exist_ok=True)
    cache_file = SCHEMAS_DIR / f"{product_type}_{mp_code}_{locale}.json"
    if not force_refresh and cache_file.exists() and (time.time() - cache_file.stat().st_mtime) < 7 * 86400:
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
        raise RuntimeError(
            f"PTD schema fetch failed ({product_type} on {mp_code}/{locale}): HTTP {r.status_code} {r.text[:250]}"
        )
    link = r.json()["schema"]["link"]["resource"]
    sc = requests.get(link, timeout=40).json()
    cache_file.write_text(json.dumps(sc, ensure_ascii=False), encoding="utf-8")
    return sc


def discover_browse_node_via_catalog(
    client: SpApiClient,
    mp_code: str,
    keywords: str,
    product_type: str,
) -> Tuple[str, str]:
    """Query live AE/SA Catalog Items API to find a valid browse classification node for product_type."""
    mp_id, region, host, _ = MARKETPLACES[mp_code]
    tok = client.get_access_token(region)
    r = client.session.get(
        f"https://{host}/catalog/2022-04-01/items",
        params={
            "marketplaceIds": mp_id,
            "keywords": keywords,
            "includedData": "classifications,productTypes",
            "pageSize": "10",
        },
        headers={"x-amz-access-token": tok, "accept": "application/json"},
        timeout=25,
    )
    if r.status_code != 200:
        return "", ""
    for item in r.json().get("items") or []:
        pts = [p.get("productType", "").upper() for p in (item.get("productTypes") or [])]
        if product_type.upper() not in pts:
            continue
        for cgrp in item.get("classifications") or []:
            for cl in cgrp.get("classifications") or []:
                cid = str(cl.get("classificationId", "") or "").strip()
                cname = str(cl.get("displayName", "") or "").strip()
                if cid.isdigit():
                    return cid, cname
    return "", ""


def _bilingual_entries(
    en_val: str,
    ar_val: str,
    mp_id: str,
    allowed_langs: List[str],
    include_marketplace: bool = True,
) -> List[Dict[str, Any]]:
    """Build atomic bilingual attribute entries (ar_AE + en_AE), filtered to schema-accepted language_tags."""
    entries: List[Dict[str, Any]] = []
    # Put ar_AE first for SA, en_AE first for AE — both present whenever both are allowed!
    pairs = [("ar_AE", ar_val), ("en_AE", en_val)]
    for lang, val in pairs:
        val_s = str(val or "").strip()
        if not val_s:
            continue
        if allowed_langs and lang not in allowed_langs:
            continue
        obj: Dict[str, Any] = {"value": val_s, "language_tag": lang}
        if include_marketplace:
            obj["marketplace_id"] = mp_id
        entries.append(obj)
    return entries


def _bilingual_list_entries(
    en_list: List[str],
    ar_list: List[str],
    mp_id: str,
    allowed_langs: List[str],
) -> List[Dict[str, Any]]:
    entries: List[Dict[str, Any]] = []
    for lang, vals in (("ar_AE", ar_list), ("en_AE", en_list)):
        if allowed_langs and lang not in allowed_langs:
            continue
        for v in vals:
            vs = str(v or "").strip()
            if vs:
                entries.append({"value": vs, "language_tag": lang, "marketplace_id": mp_id})
    return entries


def _normalize_gender(raw: str, schema_props: dict) -> str:
    low = (raw or "").strip().lower()
    enums = schema_props.get("target_gender", {}).get("items", {}).get("properties", {}).get("value", {}).get("enum") or []
    mapping = {
        "female": "female", "women": "female", "woman": "female", "femme": "female", "damen": "female",
        "male": "male", "men": "male", "man": "male", "homme": "male", "herren": "male",
        "unisex": "unisex",
    }
    cand = mapping.get(low, "female")
    if enums and cand not in enums:
        return enums[0]
    return cand


def _normalize_country_of_origin(raw: str, schema_props: dict) -> str:
    low = (raw or "").strip().lower()
    enums = schema_props.get("country_of_origin", {}).get("items", {}).get("properties", {}).get("value", {}).get("enum") or []
    if low in ("cn", "china", "chine", "cina", "صين", "الصين"):
        cand = "CN"
    elif len(raw.strip()) == 2 and raw.strip().isalpha():
        cand = raw.strip().upper()
    else:
        cand = "CN"
    if enums and cand not in enums:
        return "CN" if "CN" in enums else enums[0]
    return cand


def _pick_variation_theme(raw_theme: str, schema_props: dict) -> str:
    enums = (
        schema_props.get("variation_theme", {})
        .get("items", {})
        .get("properties", {})
        .get("name", {})
        .get("enum")
        or []
    )
    if not enums:
        return raw_theme or "SIZE/COLOR"
    if raw_theme in enums:
        return raw_theme
    for pref in ("SIZE/COLOR", "COLOR/SIZE", "SIZE_NAME/COLOR_NAME", "COLOR_NAME/SIZE_NAME", "SIZE"):
        if pref in enums:
            return pref
    return enums[0]


def _build_composite_size(
    child: Dict[str, Any],
    mp_id: str,
    schema_props: dict,
) -> Tuple[str, List[Dict[str, Any]]]:
    """
    Build the exact schema-compliant composite size attribute for the target marketplace.
    Follows project_variation_fix_lessons.md:
      - Reads exact allowed size_system / size_class / size enums from the live target schema
      - Never borrows regional size_system codes blindly
      - Handles body_type/height_type strictly according to schema properties/required
    """
    eu_disp = str(child.get("eu_size_display") or "").strip()
    letter = str(child.get("letter_size") or "").strip()
    gender_raw = _normalize_gender(child.get("target_gender", ""), schema_props)

    for comp_name in ("footwear_size", "shapewear_size", "apparel_size"):
        if comp_name not in schema_props:
            continue
        item_schema = schema_props[comp_name].get("items", {})
        cprops = item_schema.get("properties", {})

        sys_enums = cprops.get("size_system", {}).get("enum") or []
        cls_enums = cprops.get("size_class", {}).get("enum") or []
        size_enums = cprops.get("size", {}).get("enum") or []

        # Pick EU size_system when multiple are allowed; otherwise use the pinned enum
        size_system = ""
        if len(sys_enums) == 1:
            size_system = sys_enums[0]
        elif sys_enums:
            for pref in ("eu", "as3", "as4", "as6", "as8"):
                if pref in sys_enums:
                    size_system = pref
                    break
            if not size_system:
                size_system = sys_enums[0]

        # Pick numeric vs alpha token present in size_enums.
        # Match source size_system directly first (e.g. AE/SA DRESS uses `as4` == FR/ES/BE numeric_36..46,
        # whereas DE uses `as3` == numeric_34..44; mismatching causes SP-API 8541 on existing ASINs).
        size_class = "numeric"
        size_val = ""
        sizes_by_mp = child.get("sizes_by_mp") or {}
        if size_system:
            for src_mp in ("FR", "ES", "IT", "DE", "GB", "US"):
                srec = sizes_by_mp.get(src_mp) or {}
                if srec.get("size_system") == size_system and srec.get("size"):
                    cand = str(srec["size"])
                    # Guard against kids/height cm values like numeric_160 on adult as4 dresses/swimwear
                    if size_system == "as4" and comp_name in ("apparel_size", "shapewear_size") and cand.startswith("numeric_"):
                        try:
                            n_chk = int(cand.replace("numeric_", ""))
                            if n_chk < 32 or n_chk > 60:
                                continue
                        except ValueError:
                            pass
                    # Guard against <32 women's footwear sizes (e.g. numeric_31_point_5 rejected by 90004205)
                    if comp_name == "footwear_size" and cand.startswith("numeric_"):
                        try:
                            f_chk = float(cand.replace("numeric_", "").replace("_point_", "."))
                            if f_chk < 32.0:
                                cand = "numeric_32"
                        except ValueError:
                            pass
                    if not size_enums or cand in size_enums:
                        size_val = cand
                        size_class = str(srec.get("size_class") or ("numeric" if cand.startswith("numeric_") else "alpha"))
                        break
        # Fallback 1: convert DE as3 numeric -> AE/SA as4 numeric (+2 for women's dresses/swimwear)
        if not size_val and size_system == "as4" and comp_name in ("apparel_size", "shapewear_size") and gender_raw == "female":
            de_rec = sizes_by_mp.get("DE") or {}
            us_rec = sizes_by_mp.get("US") or {}
            if de_rec.get("size_system") == "as3" and str(de_rec.get("size", "")).startswith("numeric_"):
                try:
                    de_num = int(str(de_rec["size"]).replace("numeric_", ""))
                    cand_as4 = f"numeric_{de_num + 2}"
                    if not size_enums or cand_as4 in size_enums:
                        size_val = cand_as4
                        size_class = "numeric"
                except ValueError:
                    pass
            # Fallback 2: convert US as1 women's numeric (2..24) -> AE/SA as4 (+32: US 4=EU 36, US 6=EU 38, US 8=EU 40...)
            if not size_val and us_rec.get("size_system") == "as1" and str(us_rec.get("size", "")).startswith("numeric_"):
                try:
                    us_num = int(str(us_rec["size"]).replace("numeric_", ""))
                    if 2 <= us_num <= 24:
                        cand_as4 = f"numeric_{us_num + 32}"
                        if not size_enums or cand_as4 in size_enums:
                            size_val = cand_as4
                            size_class = "numeric"
                except ValueError:
                    pass
            if not size_val and eu_disp:
                try:
                    de_num = int(float(eu_disp))
                    if 30 <= de_num <= 58:
                        cand_as4 = f"numeric_{de_num + 2}"
                    elif 2 <= de_num <= 24:
                        cand_as4 = f"numeric_{de_num + 32}"
                    else:
                        cand_as4 = ""
                    if cand_as4 and (not size_enums or cand_as4 in size_enums):
                        size_val = cand_as4
                        size_class = "numeric"
                except ValueError:
                    pass
        if not size_val and eu_disp:
            # Skip height-in-cm numbers (>60) on adult apparel_size/shapewear_size so letter_size fallback runs
            try:
                eu_f = float(eu_disp)
                skip_num = comp_name in ("apparel_size", "shapewear_size") and (eu_f > 60 or eu_f < 2)
            except ValueError:
                skip_num = False
            if not skip_num:
                cand_num = f"numeric_{eu_disp.replace('.', '_point_')}"
                if not size_enums or cand_num in size_enums:
                    size_val = cand_num
                    size_class = "numeric"
                elif eu_disp in size_enums:
                    size_val = eu_disp
                    size_class = "numeric"
        if not size_val and letter:
            l_norm = letter.strip().upper()
            letter_to_enum = {
                "XXS": "xx_s", "XS": "x_s", "S": "s", "M": "m", "L": "l",
                "XL": "x_l", "XXL": "xx_l", "2XL": "xx_l",
                "3XL": "3x_l", "XXXL": "3x_l", "4XL": "4x_l", "5XL": "5x_l",
                "ONE SIZE": "one_size",
            }
            cand_cands = [
                letter_to_enum.get(l_norm, ""),
                letter.lower(),
                f"alpha_{letter.lower()}",
            ]
            for cand in cand_cands:
                if cand and (not size_enums or cand in size_enums):
                    size_val = cand
                    size_class = "alpha"
                    break
        if cls_enums and size_class not in cls_enums:
            size_class = cls_enums[0]

        entry: Dict[str, Any] = {"marketplace_id": mp_id}
        if size_system:
            entry["size_system"] = size_system
        if "size_class" in cprops and size_class:
            entry["size_class"] = size_class
        if size_val:
            entry["size"] = size_val

        if comp_name == "footwear_size":
            if "age_group" in cprops:
                entry["age_group"] = "adult"
            if "gender" in cprops:
                g_enums = cprops["gender"].get("enum") or []
                g_cand = "women" if gender_raw == "female" else ("men" if gender_raw == "male" else "unisex")
                entry["gender"] = g_cand if (not g_enums or g_cand in g_enums) else g_enums[0]
            if "width" in cprops:
                w_enums = cprops["width"].get("enum") or []
                src_fw = (child.get("sizes_by_mp", {}).get("DE") or child.get("sizes_by_mp", {}).get("FR") or {})
                w_cand = str(src_fw.get("width", "medium")).lower()
                entry["width"] = w_cand if (not w_enums or w_cand in w_enums) else ("medium" if "medium" in w_enums else w_enums[0])
        elif comp_name in ("shapewear_size", "apparel_size"):
            # Verified live on AE & SA DRESS (2026-12-09): body_type/height_type REQUIRED (error 99022 without them).
            if "body_type" in cprops:
                entry["body_type"] = "regular"
            if "height_type" in cprops:
                entry["height_type"] = "regular"

        return comp_name, [entry]

    # Fallback: plain `size` attribute (e.g. APPAREL)
    if "size" in schema_props:
        label = f"EU {eu_disp}" if eu_disp else (letter or "One Size")
        return "size", [{"value": label, "language_tag": "ar_AE" if mp_id == "A17E79C6D8DWNP" else "en_AE", "marketplace_id": mp_id}]
    return "", []


def _enforce_single_language_tag(obj: Any, mp_lang: str) -> None:
    """Recursively enforce single marketplace language_tag (en_AE on AE, ar_AE on SA) to prevent ERROR 100720."""
    if isinstance(obj, dict):
        if "language_tag" in obj:
            obj["language_tag"] = mp_lang
        for v in obj.values():
            _enforce_single_language_tag(v, mp_lang)
    elif isinstance(obj, list):
        for it in obj:
            _enforce_single_language_tag(it, mp_lang)


def _schema_anyof_enum(prop_obj: dict) -> List[str]:
    val_schema = prop_obj.get("items", {}).get("properties", {}).get("value", {})
    if "enum" in val_schema:
        return list(val_schema["enum"])
    for opt in val_schema.get("anyOf") or []:
        if "enum" in opt:
            return list(opt["enum"])
    return []


def _pick_enum_or_default(prop_obj: dict, candidates: List[str], fallback: str) -> str:
    enums = _schema_anyof_enum(prop_obj)
    if not enums:
        return candidates[0] if candidates else fallback
    low_map = {str(e).lower(): str(e) for e in enums}
    for c in candidates:
        if c and c.lower() in low_map:
            return low_map[c.lower()]
    if fallback.lower() in low_map:
        return low_map[fallback.lower()]
    return str(enums[0])


def _derive_model_name(parent: Optional[dict], child: dict, en_title: str) -> str:
    low = (en_title or "").lower()
    for kw, label in (
        ("djellaba", "Djellaba"),
        ("abaya", "Abaya"),
        ("kaftan", "Kaftan"),
        ("burkini", "Burkini"),
        ("thobe", "Thobe"),
        ("qamis", "Qamis"),
        ("sandal", "Sandals"),
        ("boot", "Boots"),
        ("pump", "Pumps"),
        ("heel", "Heels"),
        ("dress", "Dress"),
    ):
        if kw in low:
            return label
    psku = (parent or {}).get("sku") or child.get("sku") or "Classic"
    return re.sub(r"^P-", "", psku)[:40]


def compile_family_payloads(
    family: Dict[str, Any],
    translations: Dict[str, Any],
    mp_code: str,
    schema: Dict[str, Any],
    browse_node_id: str,
) -> List[Dict[str, Any]]:
    """
    Pure schema-driven compiler emitting Parent + Child SP-API payloads for mp_code (AE or SA).

    Live SP-API verification (2026-12-14, confirmed against live zero-error AE & SA listings):
      - Amazon UAE (`AE`, A2VIGQ35RCS4UG) requires ALL language-tagged attributes in `en_AE` only.
      - Amazon Saudi Arabia (`SA`, A17E79C6D8DWNP) requires ALL language-tagged attributes in `ar_AE`
        only (with Arabic title, bullets, description, keywords, and color; Amazon SA automatically
        generates the `en_AE` catalog view).
      - Mixing `en_AE` and `ar_AE` on the same SKU (in one PUT or via a follow-up PATCH) triggers
        async `ERROR 100720` (`ATTRIBUTE_SUPPRESSED`) on both AE and SA.
    """
    mp_id, _, _, _ = MARKETPLACES[mp_code]
    schema_props = schema.get("properties", {})
    req_fields = set(schema.get("required") or [])
    currency = MP_CURRENCY[mp_code]

    parent = family.get("parent")
    children = family.get("children") or []
    pt = (parent or children[0]).get("product_type", "DRESS")
    brand = (parent or children[0]).get("brand", "")
    vtheme = _pick_variation_theme((parent or children[0]).get("variation_theme", "SIZE/COLOR"), schema_props)

    # Single consistent language per marketplace: en_AE on AE, ar_AE on SA (zero 100720 errors!).
    mp_lang = "ar_AE" if mp_code == "SA" else "en_AE"

    def single_str(val: str, lang: str = mp_lang) -> List[Dict[str, Any]]:
        vs = str(val or "").strip()
        return [{"value": vs, "language_tag": lang, "marketplace_id": mp_id}] if vs else []

    def single_list(vals: List[str], lang: str = mp_lang) -> List[Dict[str, Any]]:
        return [
            {"value": str(v).strip(), "language_tag": lang, "marketplace_id": mp_id}
            for v in vals
            if str(v or "").strip()
        ]

    def populate_category_required_attrs(attrs: Dict[str, Any], rec: dict, en_title: str, is_parent: bool = False) -> None:
        gender = _normalize_gender(rec.get("target_gender", ""), schema_props)
        extra = rec.get("extra_attrs") or {}
        low_t = (en_title or "").lower()
        is_footwear = pt in ("SHOES", "SANDAL", "BOOT")

        # Apparel / Dress / Robe / Swimwear attributes
        if "department" in schema_props and not is_footwear:
            dept_cand = "womens" if gender == "female" else ("mens" if gender == "male" else "unisex-adult")
            attrs["department"] = single_str(_pick_enum_or_default(schema_props["department"], [dept_cand], "womens"))
        if "special_size_type" in schema_props:
            attrs["special_size_type"] = single_str(
                _pick_enum_or_default(schema_props["special_size_type"], ["Standard"], "Standard")
            )
        if "weave_type" in schema_props:
            attrs["weave_type"] = single_str(
                _pick_enum_or_default(schema_props["weave_type"], ["Plain"], "Plain")
            )
        if "item_length_description" in schema_props:
            attrs["item_length_description"] = single_str(
                _pick_enum_or_default(schema_props["item_length_description"], ["Maxi", "Floor Length", "Ankle Length"], "Maxi")
            )
        if "outer" in schema_props:
            outer_mat = ""
            if isinstance(extra.get("outer"), list) and extra["outer"]:
                mats = extra["outer"][0].get("material") or []
                if mats and isinstance(mats[0], dict):
                    outer_mat = str(mats[0].get("value") or "").strip()
            if not outer_mat:
                outer_mat = "Faux Leather" if is_footwear else str(rec.get("material") or rec.get("fabric_type") or "Polyester").strip()
            outer_schema = schema_props["outer"].get("items", {}).get("properties", {}).get("material", {})
            cands = [outer_mat, "Faux Leather", "Leather", "Synthetic", "Polyester"] if is_footwear else [outer_mat, "Polyester", "Rayon", "Cotton"]
            outer_val = _pick_enum_or_default(outer_schema, cands, cands[1])
            attrs["outer"] = [{
                "material": [{"value": outer_val, "language_tag": mp_lang}],
                "marketplace_id": mp_id,
            }]
        if "model_name" in schema_props:
            attrs["model_name"] = single_str(_derive_model_name(parent, rec, en_title))
        if "model_number" in schema_props and not is_parent:
            mnum = ""
            if isinstance(extra.get("model_number"), list) and extra["model_number"]:
                mnum = str(extra["model_number"][0].get("value") or "").strip()
            if not mnum:
                mnum = re.sub(r"^P-", "", (parent or {}).get("sku") or rec.get("sku") or "MODEL")[:40]
            attrs["model_number"] = [{"value": mnum[:40], "marketplace_id": mp_id}]
        if "care_instructions" in schema_props:
            raw_care = str(rec.get("care_instructions") or "").strip()
            attrs["care_instructions"] = single_str(
                _pick_enum_or_default(schema_props["care_instructions"], [raw_care, "Hand Wash Only", "Machine Wash"], "Hand Wash Only")
            )
        if "style" in schema_props:
            raw_style = ""
            if isinstance(extra.get("style"), list) and extra["style"]:
                raw_style = str(extra["style"][0].get("value") or "").strip()
            if pt == "BOOT":
                scands = [raw_style, "Classic", "Fashion", "Ankle", "Knee High"]
            elif pt == "SANDAL":
                scands = [raw_style, "Heel", "Slide", "Classic", "Dress"]
            elif pt == "SHOES":
                scands = [raw_style, "Pump", "Classic", "Dress"]
            elif pt == "ROBE":
                scands = [raw_style, "Kaftan", "Classic", "Traditional"]
            else:
                scands = [raw_style, "Kaftan", "Kimono", "Classic"]
            attrs["style"] = single_str(_pick_enum_or_default(schema_props["style"], scands, scands[-1]))
        if "closure" in schema_props:
            raw_cl = ""
            if isinstance(extra.get("closure"), list) and extra["closure"]:
                tps = extra["closure"][0].get("type") or []
                if tps and isinstance(tps[0], dict):
                    raw_cl = str(tps[0].get("value") or "").strip()
            closure_schema = schema_props["closure"].get("items", {}).get("properties", {}).get("type", {})
            c_cands = [raw_cl]
            if "zip" in low_t:
                c_cands.append("Zip")
                c_cands.append("Zipper")
            elif "lace" in low_t:
                c_cands.append("Lace-Up")
            elif "buckle" in low_t or "strap" in low_t:
                c_cands.append("Buckle")
            c_cands += ["Pull On", "Pull-On", "Slip-On", "Zipper", "Button"]
            closure_val = _pick_enum_or_default(closure_schema, c_cands, "Pull On")
            attrs["closure"] = [{
                "type": [{"value": closure_val, "language_tag": mp_lang}],
                "marketplace_id": mp_id,
            }]

        # SWIMWEAR: number_of_pieces (required on AE & SA!)
        if "number_of_pieces" in schema_props and pt == "SWIMWEAR" and not is_parent:
            npcs = 3 if ("burkini" in low_t or "3" in low_t or "veil" in low_t or "hijab" in low_t) else 1
            attrs["number_of_pieces"] = [{"value": npcs, "marketplace_id": mp_id}]

        # Footwear-specific attributes (SHOES, SANDAL, BOOT)
        if is_footwear:
            if "sole_material" in schema_props:
                raw_sole = ""
                if isinstance(extra.get("sole_material"), list) and extra["sole_material"]:
                    raw_sole = str(extra["sole_material"][0].get("value") or "").strip()
                attrs["sole_material"] = single_str(
                    _pick_enum_or_default(schema_props["sole_material"], [raw_sole, "Rubber", "Thermoplastic Elastomers", "Synthetic"], "Rubber")
                )
            if "toe_style" in schema_props:
                raw_toe = ""
                if isinstance(extra.get("toe_style"), list) and extra["toe_style"]:
                    raw_toe = str(extra["toe_style"][0].get("value") or "").strip()
                t_cands = [raw_toe]
                if "pointed" in low_t:
                    t_cands.append("Pointed Toe")
                elif "open" in low_t or pt == "SANDAL":
                    t_cands.append("Open Toe")
                elif "square" in low_t:
                    t_cands.append("Square Toe")
                t_cands += ["Pointed Toe", "Round Toe", "Open Toe"]
                attrs["toe_style"] = single_str(_pick_enum_or_default(schema_props["toe_style"], t_cands, "Round Toe"))
            if "height_map" in schema_props:
                raw_hm = ""
                if isinstance(extra.get("height_map"), list) and extra["height_map"]:
                    raw_hm = str(extra["height_map"][0].get("value") or "").strip()
                hm_cands = [raw_hm]
                if pt == "BOOT":
                    if "thigh" in low_t or "over" in low_t:
                        hm_cands += ["Knee-High", "Mid-Calf", "Ankle-High"]
                    elif "knee" in low_t:
                        hm_cands += ["Knee-High", "Mid-Calf"]
                    elif "ankle" in low_t:
                        hm_cands += ["Ankle-High", "Mid-Calf"]
                    else:
                        hm_cands += ["Mid-Calf", "Ankle-High", "Knee-High"]
                else:
                    hm_cands += ["Low Top", "Ankle-High"]
                attrs["height_map"] = single_str(_pick_enum_or_default(schema_props["height_map"], hm_cands, hm_cands[-1]))
            if "water_resistance_level" in schema_props:
                raw_wr = ""
                if isinstance(extra.get("water_resistance_level"), list) and extra["water_resistance_level"]:
                    raw_wr = str(extra["water_resistance_level"][0].get("value") or "").strip()
                wr_val = _pick_enum_or_default(schema_props["water_resistance_level"], [raw_wr, "not_water_resistant", "water_resistant"], "not_water_resistant")
                attrs["water_resistance_level"] = [{"value": wr_val, "marketplace_id": mp_id}]
            if "shaft" in schema_props and pt == "BOOT" and not is_parent:
                sh_h = "Above the Knee" if ("thigh" in low_t or "over" in low_t) else ("Knee High" if "knee" in low_t else ("Calf High" if "calf" in low_t else "Ankle"))
                attrs["shaft"] = [{
                    "height": [{"value": sh_h, "language_tag": mp_lang}],
                    "circumference": [{"value": "36", "unit": "centimeters", "language_tag": mp_lang}],
                    "marketplace_id": mp_id,
                }]

    payloads: List[Dict[str, Any]] = []

    # 1. Parent Payload (LISTING_PRODUCT_ONLY — NEVER include merchant_suggested_asin or offer!)
    if parent:
        p_tr = translations["parent"]
        p_tr_lang = p_tr[mp_lang]
        p_attrs: Dict[str, Any] = {}
        if "parentage_level" in schema_props:
            p_attrs["parentage_level"] = [{"value": "parent", "marketplace_id": mp_id}]
        if "variation_theme" in schema_props:
            p_attrs["variation_theme"] = [{"name": vtheme}]
        if "brand" in schema_props and brand:
            p_attrs["brand"] = single_str(brand)
        if "item_name" in schema_props:
            p_attrs["item_name"] = single_str(p_tr_lang["title"])
        if "product_description" in schema_props:
            p_attrs["product_description"] = single_str(p_tr_lang["description"])
        if "bullet_point" in schema_props:
            p_attrs["bullet_point"] = single_list(p_tr_lang["bullets"])
        if "generic_keyword" in schema_props:
            p_attrs["generic_keyword"] = single_str(p_tr_lang["keywords"])
        if "recommended_browse_nodes" in schema_props and browse_node_id:
            p_attrs["recommended_browse_nodes"] = [{"value": str(browse_node_id), "marketplace_id": mp_id}]
        if "country_of_origin" in schema_props:
            p_attrs["country_of_origin"] = [
                {"value": _normalize_country_of_origin(parent.get("country_of_origin", "CN"), schema_props), "marketplace_id": mp_id}
            ]
        if "batteries_required" in schema_props:
            p_attrs["batteries_required"] = [{"value": False, "marketplace_id": mp_id}]
        if "target_gender" in schema_props:
            p_attrs["target_gender"] = [
                {"value": _normalize_gender(parent.get("target_gender", ""), schema_props), "marketplace_id": mp_id}
            ]
        if "age_range_description" in schema_props:
            p_attrs["age_range_description"] = single_str("Adult")
        if "fabric_type" in schema_props:
            fab = parent.get("fabric_type") or (children[0].get("fabric_type") if children else "") or "Polyester"
            p_attrs["fabric_type"] = single_str(fab)
        if "supplier_declared_dg_hz_regulation" in req_fields:
            p_attrs["supplier_declared_dg_hz_regulation"] = [{"value": "not_applicable", "marketplace_id": mp_id}]
        populate_category_required_attrs(p_attrs, parent, p_tr["en_AE"]["title"], is_parent=True)

        payloads.append({
            "sku": parent["sku"],
            "is_parent": True,
            "product_type": pt,
            "marketplace": mp_code,
            "marketplace_id": mp_id,
            "language_tag": mp_lang,
            "requirements": "LISTING_PRODUCT_ONLY",
            "attributes": p_attrs,
        })
        _enforce_single_language_tag(p_attrs, mp_lang)

    # 2. Child Payloads (LISTING — FBA ONLY, single marketplace language en_AE for AE / ar_AE for SA, ASIN + GTIN matching)
    for ch in children:
        csku = ch["sku"]
        color_key = ch["canonical_color"]
        c_tr = translations["colors"][color_key]
        c_tr_lang = c_tr[mp_lang]
        c_titles = translations["children_titles"][csku]

        attrs: Dict[str, Any] = {}
        if parent:
            if "parentage_level" in schema_props:
                attrs["parentage_level"] = [{"value": "child", "marketplace_id": mp_id}]
            if "child_parent_sku_relationship" in schema_props:
                attrs["child_parent_sku_relationship"] = [{
                    "child_relationship_type": "variation",
                    "parent_sku": parent["sku"],
                    "marketplace_id": mp_id,
                }]
            if "variation_theme" in schema_props:
                attrs["variation_theme"] = [{"name": vtheme}]

        if "brand" in schema_props and (ch.get("brand") or brand):
            attrs["brand"] = single_str(ch.get("brand") or brand)
        if "manufacturer" in schema_props and (ch.get("manufacturer") or brand):
            attrs["manufacturer"] = single_str(ch.get("manufacturer") or brand)

        # Composite size (schema-pinned for AE/SA) — computed BEFORE titles so title size suffix
        # always matches the exact numeric size displayed in Amazon's AE/SA dropdown (e.g. as4 36..46).
        size_key, size_val = _build_composite_size(ch, mp_id, schema_props)
        if size_key and size_val:
            attrs[size_key] = size_val

        en_title = c_titles["en_AE"]
        ar_title = c_titles["ar_AE"]
        old_num = str(ch.get("eu_size_display") or "").strip()
        new_size_tok = str((size_val[0].get("size") if size_val else "") or "")
        m_num = re.fullmatch(r"numeric_(\d+(?:_point_\d+)?)", new_size_tok)
        if old_num and m_num:
            new_num = m_num.group(1).replace("_point_", ".")
            if new_num != old_num:
                en_title = re.sub(rf"\bEU\s*{re.escape(old_num)}\b", f"EU {new_num}", en_title)
                ar_title = re.sub(rf"أوروبي\s*{re.escape(old_num)}\b", f"أوروبي {new_num}", ar_title)

        chosen_title = ar_title if mp_lang == "ar_AE" else en_title

        if "item_name" in schema_props:
            attrs["item_name"] = single_str(chosen_title)
        if "product_description" in schema_props:
            attrs["product_description"] = single_str(c_tr_lang["description"])
        if "bullet_point" in schema_props:
            attrs["bullet_point"] = single_list(c_tr_lang["bullets"])
        if "generic_keyword" in schema_props:
            attrs["generic_keyword"] = single_str(c_tr_lang["keywords"])
        if "color" in schema_props:
            attrs["color"] = single_str(c_tr_lang["color"])

        # GTIN + merchant_suggested_asin so Amazon attaches to the existing global ASIN (keeps reviews!)
        gtin = str(ch.get("gtin") or "").strip()
        gtin_type = str(ch.get("gtin_type") or "gtin").strip().lower()
        if gtin and "externally_assigned_product_identifier" in schema_props:
            if gtin_type == "gtin" and len(gtin) == 13 and gtin.isdigit():
                gtin = "0" + gtin
            attrs["externally_assigned_product_identifier"] = [
                {"type": gtin_type, "value": gtin, "marketplace_id": mp_id}
            ]
        asin = str(ch.get("asin") or "").strip()
        if asin and "merchant_suggested_asin" in schema_props:
            attrs["merchant_suggested_asin"] = [{"value": asin, "marketplace_id": mp_id}]

        if "recommended_browse_nodes" in schema_props and browse_node_id:
            attrs["recommended_browse_nodes"] = [{"value": str(browse_node_id), "marketplace_id": mp_id}]

        # Live Amazon CDN images
        imgs = ch.get("images") or []
        if imgs and "main_product_image_locator" in schema_props:
            attrs["main_product_image_locator"] = [{"media_location": imgs[0], "marketplace_id": mp_id}]
        for idx, url in enumerate(imgs[1:9], start=1):
            k = f"other_product_image_locator_{idx}"
            if k in schema_props:
                attrs[k] = [{"media_location": url, "marketplace_id": mp_id}]

        # Mandatory / standard product metadata
        if "condition_type" in schema_props:
            attrs["condition_type"] = [{"value": "new_new", "marketplace_id": mp_id}]
        if "target_gender" in schema_props:
            attrs["target_gender"] = [
                {"value": _normalize_gender(ch.get("target_gender", ""), schema_props), "marketplace_id": mp_id}
            ]
        if "age_range_description" in schema_props:
            attrs["age_range_description"] = single_str("Adult")
        if "country_of_origin" in schema_props:
            attrs["country_of_origin"] = [
                {"value": _normalize_country_of_origin(ch.get("country_of_origin", "CN"), schema_props), "marketplace_id": mp_id}
            ]
        if "fabric_type" in schema_props:
            attrs["fabric_type"] = single_str(ch.get("fabric_type") or "Polyester")
        if "material" in schema_props:
            mat_val = ch.get("material") or ch.get("fabric_type") or ("Faux Leather" if pt in ("SHOES", "SANDAL", "BOOT") else "Polyester")
            attrs["material"] = single_str(mat_val)
        if "batteries_required" in schema_props:
            attrs["batteries_required"] = [{"value": False, "marketplace_id": mp_id}]
        if "supplier_declared_dg_hz_regulation" in req_fields:
            attrs["supplier_declared_dg_hz_regulation"] = [{"value": "not_applicable", "marketplace_id": mp_id}]
        populate_category_required_attrs(attrs, ch, en_title, is_parent=False)

        # Package dimensions & weight (fill any missing L/W/H keys so partial EU dims never trigger 99022!)
        if "item_package_dimensions" in schema_props:
            def_dims = (30, 20, 12) if pt in ("SHOES", "SANDAL", "BOOT") else (25, 20, 4)
            if ch.get("package_dims"):
                pd = dict(ch["package_dims"])
                for k_dim, def_v in zip(("length", "width", "height"), def_dims):
                    if k_dim not in pd or not isinstance(pd[k_dim], dict) or "value" not in pd[k_dim]:
                        pd[k_dim] = {"unit": "centimeters", "value": def_v}
                pd["marketplace_id"] = mp_id
                attrs["item_package_dimensions"] = [pd]
            else:
                attrs["item_package_dimensions"] = [{
                    "length": {"unit": "centimeters", "value": def_dims[0]},
                    "width": {"unit": "centimeters", "value": def_dims[1]},
                    "height": {"unit": "centimeters", "value": def_dims[2]},
                    "marketplace_id": mp_id,
                }]
        if "item_package_weight" in schema_props:
            def_w = 750 if pt in ("SHOES", "SANDAL", "BOOT") else 450
            if ch.get("package_weight") and isinstance(ch["package_weight"], dict) and ch["package_weight"].get("value") and ch["package_weight"].get("unit"):
                pw = dict(ch["package_weight"])
                pw["marketplace_id"] = mp_id
                attrs["item_package_weight"] = [pw]
            else:
                attrs["item_package_weight"] = [{"unit": "grams", "value": def_w, "marketplace_id": mp_id}]
        if ("unit_count" in req_fields or pt == "SHOE_INSERT") and "unit_count" in schema_props and "unit_count" not in attrs:
            attrs["unit_count"] = [{"value": 1, "type": {"value": "count", "language_tag": mp_lang}, "marketplace_id": mp_id}]

        # FBA ONLY (User requirement #1) — fulfillment_availability schema has additionalProperties:false (NO marketplace_id!)
        if "fulfillment_availability" in schema_props:
            attrs["fulfillment_availability"] = [
                {"fulfillment_channel_code": "AMAZON_EU"}
            ]

        # Pricing (AED / SAR via USD-pegged rates; fallback to sibling median EUR price if missing on a child)
        eur_price = ch.get("base_eur_price")
        if not eur_price or float(eur_price) <= 0:
            sib_prices = sorted(
                float(x["base_eur_price"])
                for x in (family.get("children") or [])
                if x.get("base_eur_price") and float(x["base_eur_price"]) > 0
            )
            eur_price = sib_prices[len(sib_prices) // 2] if sib_prices else 29.99
        if eur_price and float(eur_price) > 0:
            our_price = convert_eur_price(float(eur_price), mp_code, multiplier=1.0)
            list_price = convert_eur_price(float(eur_price), mp_code, multiplier=1.30)
            if "purchasable_offer" in schema_props:
                attrs["purchasable_offer"] = [{
                    "marketplace_id": mp_id,
                    "currency": currency,
                    "audience": "ALL",
                    "our_price": [{"schedule": [{"value_with_tax": our_price}]}],
                }]
            if "list_price" in schema_props:
                attrs["list_price"] = [{
                    "marketplace_id": mp_id,
                    "currency": currency,
                    "value_with_tax": list_price,
                }]

        _enforce_single_language_tag(attrs, mp_lang)
        payloads.append({
            "sku": csku,
            "is_parent": False,
            "asin": asin,
            "product_type": pt,
            "marketplace": mp_code,
            "marketplace_id": mp_id,
            "language_tag": mp_lang,
            "requirements": "LISTING",
            "attributes": attrs,
        })

    return payloads


def main() -> int:
    ap = argparse.ArgumentParser(description="Compile schema-driven bilingual SP-API payloads for AE and SA.")
    ap.add_argument("--family-dir", required=True, help="Directory with source_family.json & translations_mena.json")
    ap.add_argument("--markets", default="AE,SA", help="Comma-separated target marketplaces (AE,SA)")
    ap.add_argument("--browse-node-ae", default="", help="Optional override browse node ID for AE")
    ap.add_argument("--browse-node-sa", default="", help="Optional override browse node ID for SA")
    ap.add_argument("--refresh-schema", action="store_true", help="Force re-fetch of PTD JSON schema")
    args = ap.parse_args()

    fdir = Path(args.family_dir)
    family = json.loads((fdir / "source_family.json").read_text(encoding="utf-8"))
    trans = json.loads((fdir / "translations_mena.json").read_text(encoding="utf-8"))
    bn_cfg = json.loads(BROWSE_NODES_PATH.read_text(encoding="utf-8"))

    pt = (family.get("parent") or family["children"][0]).get("product_type", "DRESS")
    creds = load_credentials()
    client = SpApiClient(creds)

    for mp_code in [m.strip().upper() for m in args.markets.split(",") if m.strip()]:
        schema = fetch_ptd_schema(client, mp_code, pt, locale="DEFAULT", force_refresh=args.refresh_schema)
        override_bn = args.browse_node_ae if mp_code == "AE" else args.browse_node_sa
        bn = override_bn or bn_cfg.get(pt, {}).get("default", {}).get(mp_code, "")
        if not bn:
            # Gender/title-aware fallback for generic product types (APPAREL, TUNIC, COAT, SHIRT, OUTERWEAR, etc.)
            g_src = str((family.get("parent") or family["children"][0]).get("target_gender", "")).lower()
            t_src = (trans.get("parent", {}).get("en_AE", {}).get("title") or "").lower()
            if any(w in t_src for w in ("burkini", "swimsuit", "swimwear")):
                bn = bn_cfg.get("SWIMWEAR", {}).get("default", {}).get(mp_code, "")
            elif g_src == "male" or any(w in t_src for w in ("men", "thobe", "qamis", "kandora", "dishdasha", "jubba")):
                bn = bn_cfg.get("ROBE", {}).get("default", {}).get(mp_code, "")
            elif any(w in t_src for w in ("boot",)):
                bn = bn_cfg.get("BOOT", {}).get("default", {}).get(mp_code, "")
            elif any(w in t_src for w in ("sandal",)):
                bn = bn_cfg.get("SANDAL", {}).get("default", {}).get(mp_code, "")
            elif any(w in t_src for w in ("heel", "pump", "shoe", "stiletto", "mule", "loafer", "flat")):
                bn = bn_cfg.get("SHOES", {}).get("default", {}).get(mp_code, "")
            elif any(w in t_src for w in ("abaya", "djellaba", "kaftan", "dress", "jalabiya", "hijab")):
                bn = bn_cfg.get("DRESS", {}).get("default", {}).get(mp_code, "")
        if not bn:
            sample_kw = trans.get("parent", {}).get("en_AE", {}).get("title", pt)[:50]
            bn, bn_label = discover_browse_node_via_catalog(client, mp_code, sample_kw, pt)
            if bn:
                print(f"  [{mp_code}] Auto-discovered browse node {bn} ({bn_label}) for {pt}")
            else:
                print(f"  [WARN] [{mp_code}] No browse node configured/discovered for {pt} — pass --browse-node-{mp_code.lower()} or update browse_nodes.json")

        payloads = compile_family_payloads(family, trans, mp_code, schema, bn)
        out_path = fdir / f"spapi_payload_{mp_code}.json"
        out_path.write_text(json.dumps(payloads, ensure_ascii=False, indent=2), encoding="utf-8")
        req_fields = schema.get("required", [])
        child_missing = sorted({f for p in payloads if not p["is_parent"] for f in req_fields if f not in p["attributes"]})
        print(f"Saved {out_path} ({len(payloads)} SKUs, PT={pt}, browse_node={bn or 'NONE'})")
        if child_missing:
            print(f"  [WARN] Missing top-level schema required fields on children: {child_missing}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
