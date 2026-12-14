#!/usr/bin/env python3
"""
Live multi-marketplace SP-API extractor for an existing Amazon product family.

Given any child SKU or parent SKU, resolves the TRUE live variation parent and
all child SKUs on EU/UK/US, merges the richest attributes across marketplaces
(FR for 5-bullet descriptions/materials, DE for EU dress sizing & EUR price,
UK/US for clean English baseline, Catalog API fallback for GTINs/images), and
saves `source_family.json` into the product's working directory under
`/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/`.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import time
import urllib.parse
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-scripts")
from spapi_auth import MARKETPLACES, SpApiClient, load_credentials

DEFAULT_SOURCE_MARKETS = ["FR", "DE", "UK", "US"]
DEFAULT_OUT_ROOT = Path("/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai")


def _first_val(attrs: dict, key: str) -> str:
    arr = attrs.get(key) or []
    if not arr or not isinstance(arr, list):
        return ""
    item = arr[0]
    if isinstance(item, dict):
        return str(item.get("value", "") or "").strip()
    return str(item).strip()


def _extract_images(attrs: dict) -> List[str]:
    urls: List[str] = []
    main = attrs.get("main_product_image_locator") or []
    for entry in main:
        loc = str(entry.get("media_location", "") or "").strip()
        if loc and loc not in urls:
            urls.append(loc)
    for i in range(1, 9):
        for entry in attrs.get(f"other_product_image_locator_{i}") or []:
            loc = str(entry.get("media_location", "") or "").strip()
            if loc and loc not in urls:
                urls.append(loc)
    return urls


def _extract_price(offers: List[dict]) -> Tuple[Optional[float], str]:
    for off in offers or []:
        if off.get("offerType") == "B2C" or off.get("audience", {}).get("value") == "ALL":
            p = off.get("price") or {}
            amt = p.get("amount")
            cur = p.get("currencyCode") or p.get("currency") or ""
            if amt is not None:
                try:
                    return float(amt), str(cur).upper()
                except ValueError:
                    pass
    for off in offers or []:
        p = off.get("price") or {}
        amt = p.get("amount")
        cur = p.get("currencyCode") or p.get("currency") or ""
        if amt is not None:
            try:
                return float(amt), str(cur).upper()
            except ValueError:
                pass
    return None, ""


def _extract_gtin(attrs: dict) -> Tuple[str, str]:
    for entry in attrs.get("externally_assigned_product_identifier") or []:
        val = str(entry.get("value", "") or "").strip()
        typ = str(entry.get("type", "") or "").strip().lower()
        if val and typ:
            return val, typ
    return "", ""


def _extract_size_token(attrs: dict) -> Dict[str, Any]:
    """Extract structured size info from apparel_size, shapewear_size, footwear_size, or flat size."""
    for comp in ("apparel_size", "shapewear_size", "footwear_size"):
        arr = attrs.get(comp) or []
        if arr and isinstance(arr[0], dict):
            obj = {k: v for k, v in arr[0].items() if k != "marketplace_id"}
            obj["_composite"] = comp
            return obj
    flat = _first_val(attrs, "size")
    if flat:
        return {"_composite": "size", "size": flat}
    return {}


ALPHA_TOKEN_MAP = {
    "xx_s": "XXS", "x_s": "XS", "s": "S", "m": "M", "l": "L",
    "x_l": "XL", "xx_l": "XXL", "xxx_l": "3XL", "3x_l": "3XL",
    "4x_l": "4XL", "5x_l": "5XL", "6x_l": "6XL",
    "xs": "XS", "xl": "XL", "xxl": "XXL", "2xl": "XXL", "3xl": "3XL", "4xl": "4XL", "5xl": "5XL",
    "one_size": "One Size",
}


def _parse_numeric_eu_size(size_obj: Dict[str, Any], titles: List[str]) -> Tuple[str, str]:
    """Return (eu_numeric_display, alpha_letter_display) without ever confusing UK/US shoe sizes for EU."""
    raw = str(size_obj.get("size", "") or "").strip()
    sys_name = str(size_obj.get("size_system", "") or "").lower()
    cls_name = str(size_obj.get("size_class", "") or "").lower()

    # 1) Pure alpha sizes (e.g. men's robes: m, l, x_l, xx_l, 3x_l, 4x_l)
    low_raw = raw.lower()
    if low_raw in ALPHA_TOKEN_MAP:
        return "", ALPHA_TOKEN_MAP[low_raw]
    m_al = re.match(r"^alpha_(.+)$", low_raw)
    if m_al:
        k = m_al.group(1)
        return "", ALPHA_TOKEN_MAP.get(k, k.upper())
    if cls_name == "alpha" and raw:
        return "", ALPHA_TOKEN_MAP.get(low_raw, raw.upper())

    # 2) If footwear size came from UK or US system (not EU!), extract explicit EU-XX from titles first
    if sys_name in ("uk_footwear_size_system", "us_footwear_size_system"):
        for t in titles:
            m_eu = re.search(r"\bEU[-\s]?(\d{2}(?:\.5)?)\b", t or "", re.I)
            if m_eu:
                return m_eu.group(1), ""
        # Fallback numeric conversion for women's footwear (UK + 33 / US + 31)
        m_num = re.match(r"^numeric_(\d+(?:_point_\d+)?)$", raw, re.I)
        if m_num:
            val = float(m_num.group(1).replace("_point_", "."))
            eu_est = val + (33 if sys_name == "uk_footwear_size_system" else 31)
            s_eu = str(int(eu_est)) if eu_est.is_integer() else str(eu_est)
            return s_eu, ""

    # 3) Standard numeric token (EU dress / swimwear / footwear)
    if raw:
        m = re.match(r"^numeric_(\d+(?:_point_\d+)?)$", raw, re.I)
        if m:
            return m.group(1).replace("_point_", "."), ""
        return raw, ""

    # 4) Fallback: extract trailing "(L=38)" or "(38)" from titles
    for t in titles:
        m_eu = re.search(r"\bEU[-\s]?(\d{2}(?:\.5)?)\b", t or "", re.I)
        if m_eu:
            return m_eu.group(1), ""
        m_t = re.search(r"\((?:[XSML0-9]+\s*=\s*)?(\d{2}(?:\.5)?)\)\s*$", t or "", re.I)
        if m_t:
            return m_t.group(1), ""
    return "", ""


def _extract_letter_size_from_titles(titles: List[str]) -> str:
    for t in titles:
        m = re.search(r"\(\s*(XXXL|3XL|2XL|XXL|XL|XS|[SML]|4XL|5XL|One\s*Size)\s*(?:=|\))", t or "", re.I)
        if m:
            return m.group(1).upper().replace("ONE SIZE", "One Size")
    return ""


def _catalog_fallback(client: SpApiClient, mp_code: str, asin: str) -> Tuple[List[str], Tuple[str, str]]:
    """Fetch images and GTINs from Catalog Items API when missing on seller listing."""
    if not asin:
        return [], ("", "")
    mp_id, region, host, _ = MARKETPLACES[mp_code]
    tok = client.get_access_token(region)
    r = client.session.get(
        f"https://{host}/catalog/2022-04-01/items/{asin}",
        params={"marketplaceIds": mp_id, "includedData": "identifiers,images"},
        headers={"x-amz-access-token": tok, "accept": "application/json"},
        timeout=25,
    )
    if r.status_code != 200:
        return [], ("", "")
    data = r.json()
    gtin, gtin_type = "", ""
    for id_grp in data.get("identifiers") or []:
        for ident in id_grp.get("identifiers") or []:
            it = str(ident.get("identifierType", "")).upper()
            iv = str(ident.get("identifier", "")).strip()
            if it in ("EAN", "GTIN", "UPC") and iv:
                gtin = iv
                gtin_type = it.lower()
                if it == "EAN":
                    break
        if gtin:
            break

    # Pick highest-resolution image per variant (MAIN first, then PT01..PT08)
    best_by_var: Dict[str, Tuple[int, str]] = {}
    for img_grp in data.get("images") or []:
        for im in img_grp.get("images") or []:
            var = str(im.get("variant", "")).upper()
            link = str(im.get("link", "")).strip()
            area = int(im.get("width", 0) or 0) * int(im.get("height", 0) or 0)
            if var and link and area >= best_by_var.get(var, (-1, ""))[0]:
                best_by_var[var] = (area, link)
    ordered_vars = ["MAIN"] + [f"PT0{i}" for i in range(1, 9)]
    urls = [best_by_var[v][1] for v in ordered_vars if v in best_by_var]
    return urls, (gtin, gtin_type)


def get_listing_safe(client: SpApiClient, mp_code: str, sku: str) -> Optional[dict]:
    """Fetch a listing with bounded retry on 429/5xx."""
    mp_id, region, host, _ = MARKETPLACES[mp_code]
    seller_id = client.creds.seller_ids.get(region)
    if not seller_id or region not in client.creds.refresh_tokens:
        return None
    tok = client.get_access_token(region)
    encoded = urllib.parse.quote(sku, safe="")
    url = f"https://{host}/listings/2021-08-01/items/{seller_id}/{encoded}"
    for attempt in range(4):
        r = client.session.get(
            url,
            params={
                "marketplaceIds": mp_id,
                "includedData": "summaries,attributes,relationships,offers,issues",
            },
            headers={"x-amz-access-token": tok, "accept": "application/json"},
            timeout=25,
        )
        if r.status_code == 200:
            return r.json()
        if r.status_code == 404:
            return None
        if r.status_code in (429, 500, 502, 503, 504):
            time.sleep(1.5 * (2 ** attempt))
            continue
        return None
    return None


def merge_sku_records(
    sku: str,
    per_mp: Dict[str, dict],
    is_parent: bool,
    catalog_imgs: Optional[List[str]] = None,
    catalog_gtin: Tuple[str, str] = ("", ""),
) -> Dict[str, Any]:
    """Pure deterministic merger combining FR (rich copy), DE (EU dress sizing & EUR price), UK/US (English)."""
    # Determine asin, productType, createdDate
    asin = ""
    product_type = ""
    created_dates: List[str] = []
    variation_theme = ""
    parent_sku = ""
    child_skus: List[str] = []

    for mp in ("FR", "DE", "UK", "US"):
        rec = per_mp.get(mp)
        if not rec:
            continue
        for s in rec.get("summaries") or []:
            if not asin and s.get("asin"):
                asin = str(s["asin"]).strip()
            if not product_type and s.get("productType"):
                product_type = str(s["productType"]).strip()
            if s.get("createdDate"):
                created_dates.append(str(s["createdDate"])[:10])
        for rg in rec.get("relationships") or []:
            for rel in rg.get("relationships") or []:
                if not variation_theme and rel.get("variationTheme", {}).get("theme"):
                    variation_theme = str(rel["variationTheme"]["theme"]).strip()
                if not parent_sku and rel.get("parentSkus"):
                    parent_sku = str(rel["parentSkus"][0]).strip()
                for cs in rel.get("childSkus") or []:
                    if cs not in child_skus:
                        child_skus.append(str(cs).strip())

    # Pick richest copy per marketplace
    titles_by_mp: Dict[str, str] = {}
    bullets_by_mp: Dict[str, List[str]] = {}
    desc_by_mp: Dict[str, str] = {}
    keywords_by_mp: Dict[str, str] = {}
    colors_by_mp: Dict[str, str] = {}
    sizes_by_mp: Dict[str, Dict[str, Any]] = {}
    prices_by_mp: Dict[str, Dict[str, Any]] = {}
    images: List[str] = []
    gtin, gtin_type = "", ""
    brand = ""
    manufacturer = ""
    country_of_origin = ""
    fabric_type = ""
    material = ""
    care_instructions = ""
    target_gender = ""
    age_range = ""
    package_dims: Dict[str, Any] = {}
    package_weight: Dict[str, Any] = {}
    extra_attrs: Dict[str, Any] = {}

    for mp in ("FR", "DE", "UK", "US"):
        rec = per_mp.get(mp)
        if not rec:
            continue
        attrs = rec.get("attributes") or {}
        t = _first_val(attrs, "item_name")
        if t:
            titles_by_mp[mp] = t
        bs = [str(x.get("value", "")).strip() for x in (attrs.get("bullet_point") or []) if str(x.get("value", "")).strip()]
        if bs:
            bullets_by_mp[mp] = bs
        d = _first_val(attrs, "product_description")
        if d:
            desc_by_mp[mp] = d
        kw = _first_val(attrs, "generic_keyword")
        if kw:
            keywords_by_mp[mp] = kw
        col = _first_val(attrs, "color") or _first_val(attrs, "color_name")
        if col:
            colors_by_mp[mp] = col
        sz = _extract_size_token(attrs)
        if sz:
            sizes_by_mp[mp] = sz
        amt, cur = _extract_price(rec.get("offers") or [])
        if amt is not None and cur:
            prices_by_mp[mp] = {"amount": amt, "currency": cur}

        mp_imgs = _extract_images(attrs)
        if len(mp_imgs) > len(images):
            images = mp_imgs
        if not gtin:
            g, gt = _extract_gtin(attrs)
            if g:
                gtin, gtin_type = g, gt
        if not brand:
            brand = _first_val(attrs, "brand")
        if not manufacturer:
            manufacturer = _first_val(attrs, "manufacturer")
        if not country_of_origin:
            country_of_origin = _first_val(attrs, "country_of_origin")
        if not fabric_type:
            fabric_type = _first_val(attrs, "fabric_type")
        if not material:
            material = _first_val(attrs, "material")
        if not care_instructions:
            care_instructions = _first_val(attrs, "care_instructions")
        if not target_gender:
            target_gender = _first_val(attrs, "target_gender")
        if not age_range:
            age_range = _first_val(attrs, "age_range_description")
        if not package_dims and attrs.get("item_package_dimensions"):
            package_dims = {k: v for k, v in attrs["item_package_dimensions"][0].items() if k != "marketplace_id"}
        if not package_weight and attrs.get("item_package_weight"):
            package_weight = {k: v for k, v in attrs["item_package_weight"][0].items() if k != "marketplace_id"}

        # Preserve useful category-specific technical attributes from UK/US/FR
        for key in (
            "style", "pattern", "occasion_type", "sleeve", "neck", "collar_style",
            "closure", "heel", "sole_material", "outer", "insole", "shaft",
            "height_map", "strap_type", "shoe_type", "toe_style", "water_resistance_level",
            "special_feature", "lifestyle", "fit_type", "length", "seasons",
            "batteries_required", "supplier_declared_dg_hz_regulation",
            "model_number", "model_name", "color_map",
        ):
            if key not in extra_attrs and attrs.get(key):
                extra_attrs[key] = attrs[key]

    if catalog_imgs and len(catalog_imgs) > len(images):
        images = catalog_imgs
    if not gtin and catalog_gtin[0]:
        gtin, gtin_type = catalog_gtin

    # Resolve canonical EU size for AE/SA:
    # Prefer EU footwear_size_system or DE/FR sizes; avoid mistaking UK/US shoe numbers for EU.
    eu_size_obj = {}
    for mp_pref in ("DE", "FR", "UK", "US"):
        cand = sizes_by_mp.get(mp_pref)
        if cand and str(cand.get("size_system", "")).lower() in ("eu_footwear_size_system", "as3", "as4"):
            eu_size_obj = cand
            break
    if not eu_size_obj:
        eu_size_obj = sizes_by_mp.get("DE") or sizes_by_mp.get("FR") or sizes_by_mp.get("UK") or sizes_by_mp.get("US") or {}
    all_titles = [
        titles_by_mp.get("DE", ""),
        titles_by_mp.get("FR", ""),
        titles_by_mp.get("UK", ""),
        titles_by_mp.get("US", ""),
    ]
    eu_size_display, alpha_from_size = _parse_numeric_eu_size(eu_size_obj, all_titles)
    letter_size = alpha_from_size or _extract_letter_size_from_titles(all_titles)

    # Resolve EUR base price (prefer FR/DE EUR; fallback to UK GBP * 1.16 or US USD * 0.92)
    base_eur: Optional[float] = None
    if "FR" in prices_by_mp and prices_by_mp["FR"]["currency"] == "EUR":
        base_eur = prices_by_mp["FR"]["amount"]
    elif "DE" in prices_by_mp and prices_by_mp["DE"]["currency"] == "EUR":
        base_eur = prices_by_mp["DE"]["amount"]
    elif "UK" in prices_by_mp and prices_by_mp["UK"]["currency"] == "GBP":
        base_eur = round(prices_by_mp["UK"]["amount"] / 0.86, 2)
    elif "US" in prices_by_mp and prices_by_mp["US"]["currency"] == "USD":
        base_eur = round(prices_by_mp["US"]["amount"] / 1.087, 2)

    # Canonical English color key (UK -> US -> FR -> DE)
    canonical_color = (
        colors_by_mp.get("UK")
        or colors_by_mp.get("US")
        or colors_by_mp.get("FR")
        or colors_by_mp.get("DE")
        or "Default"
    ).strip()

    return {
        "sku": sku,
        "is_parent": is_parent,
        "asin": asin,
        "product_type": product_type or "DRESS",
        "variation_theme": variation_theme or "SIZE/COLOR",
        "parent_sku": parent_sku,
        "child_skus": child_skus,
        "earliest_created_date": min(created_dates) if created_dates else "",
        "brand": brand,
        "manufacturer": manufacturer or brand,
        "country_of_origin": country_of_origin or "CN",
        "target_gender": target_gender,
        "age_range_description": age_range or "Adult",
        "fabric_type": fabric_type,
        "material": material,
        "care_instructions": care_instructions,
        "canonical_color": canonical_color,
        "colors_by_mp": colors_by_mp,
        "eu_size_display": eu_size_display,
        "letter_size": letter_size,
        "sizes_by_mp": sizes_by_mp,
        "gtin": gtin,
        "gtin_type": gtin_type,
        "base_eur_price": base_eur,
        "prices_by_mp": prices_by_mp,
        "images": images,
        "titles_by_mp": titles_by_mp,
        "bullets_by_mp": bullets_by_mp,
        "desc_by_mp": desc_by_mp,
        "keywords_by_mp": keywords_by_mp,
        "package_dims": package_dims,
        "package_weight": package_weight,
        "extra_attrs": extra_attrs,
    }


def extract_family(
    client: SpApiClient,
    seed_sku: str,
    source_markets: List[str],
) -> Dict[str, Any]:
    """Resolve true parent + all children from live SP-API across source_markets."""
    seed_per_mp: Dict[str, dict] = {}
    for mp in source_markets:
        rec = get_listing_safe(client, mp, seed_sku)
        if rec:
            seed_per_mp[mp] = rec
        time.sleep(0.25)

    if not seed_per_mp:
        raise RuntimeError(f"Seed SKU '{seed_sku}' not found in any of {source_markets}")

    # Resolve parent SKU (seed might already be parent or a child)
    parent_sku = ""
    is_seed_parent = False
    for rec in seed_per_mp.values():
        for rg in rec.get("relationships") or []:
            for rel in rg.get("relationships") or []:
                if rel.get("childSkus"):
                    is_seed_parent = True
                    parent_sku = seed_sku
                    break
                if rel.get("parentSkus"):
                    parent_sku = str(rel["parentSkus"][0]).strip()
            if parent_sku:
                break
        if parent_sku:
            break

    if not parent_sku:
        # Standalone SKU with no variation parent
        parent_merged = None
        child_skus = [seed_sku]
    else:
        parent_per_mp: Dict[str, dict] = {}
        if is_seed_parent:
            parent_per_mp = seed_per_mp
        else:
            for mp in source_markets:
                rec = get_listing_safe(client, mp, parent_sku)
                if rec:
                    parent_per_mp[mp] = rec
                time.sleep(0.25)
        parent_merged = merge_sku_records(parent_sku, parent_per_mp, is_parent=True)
        child_skus = list(parent_merged["child_skus"])
        if not is_seed_parent and seed_sku not in child_skus:
            child_skus.append(seed_sku)

    children_merged: List[Dict[str, Any]] = []
    for csku in child_skus:
        if csku == seed_sku and not is_seed_parent:
            c_per_mp = seed_per_mp
        else:
            c_per_mp = {}
            for mp in source_markets:
                rec = get_listing_safe(client, mp, csku)
                if rec:
                    c_per_mp[mp] = rec
                time.sleep(0.22)
        if not c_per_mp:
            print(f"  [WARN] Child SKU {csku} returned 404 across {source_markets} — skipped")
            continue

        tmp = merge_sku_records(csku, c_per_mp, is_parent=False)
        cat_imgs: List[str] = []
        cat_gtin = ("", "")
        if (not tmp["images"] or not tmp["gtin"]) and tmp["asin"]:
            anchor_mp = next((m for m in source_markets if m in c_per_mp), source_markets[0])
            cat_imgs, cat_gtin = _catalog_fallback(client, anchor_mp, tmp["asin"])
            time.sleep(0.25)
            tmp = merge_sku_records(csku, c_per_mp, is_parent=False, catalog_imgs=cat_imgs, catalog_gtin=cat_gtin)
        if parent_sku and not tmp["parent_sku"]:
            tmp["parent_sku"] = parent_sku
        children_merged.append(tmp)
        print(
            f"  [EXTRACTED] {csku:22s} | ASIN={tmp['asin']} | color={tmp['canonical_color']!r:18s} "
            f"| EU={tmp['eu_size_display'] or '?':4s} ({tmp['letter_size'] or '?':3s}) "
            f"| EUR={tmp['base_eur_price']} | imgs={len(tmp['images'])} | gtin={tmp['gtin'] or 'MISSING'}"
        )

    # Backfill parent metadata from children where parent is sparse (e.g. brand/product_type)
    if parent_merged and children_merged:
        if not parent_merged["brand"]:
            parent_merged["brand"] = children_merged[0]["brand"]
        if not parent_merged["product_type"]:
            parent_merged["product_type"] = children_merged[0]["product_type"]
        if not parent_merged["country_of_origin"]:
            parent_merged["country_of_origin"] = children_merged[0]["country_of_origin"]
        if not parent_merged["target_gender"]:
            parent_merged["target_gender"] = children_merged[0]["target_gender"]

    return {
        "schema_version": 1,
        "seed_sku": seed_sku,
        "source_markets": source_markets,
        "parent": parent_merged,
        "children": children_merged,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Extract a live Amazon product family from EU/UK/US SP-API.")
    ap.add_argument("--sku", required=True, help="Any child SKU or parent SKU in the variation family")
    ap.add_argument("--markets", default=",".join(DEFAULT_SOURCE_MARKETS), help="Ordered source marketplaces")
    ap.add_argument("--out-dir", default="", help="Output directory (defaults to product-pages-templates-ai/mena-<parent>)")
    args = ap.parse_args()

    source_markets = [m.strip().upper() for m in args.markets.split(",") if m.strip()]
    creds = load_credentials()
    client = SpApiClient(creds)

    print(f"=== Extracting live family for seed SKU: {args.sku} (markets={source_markets}) ===")
    family = extract_family(client, args.sku.strip(), source_markets)

    parent_id = (family["parent"] or {}).get("sku") or args.sku.strip()
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_ROOT / f"mena-{parent_id}")
    out_dir.mkdir(parents=True, exist_ok=True)
    out_path = out_dir / "source_family.json"
    out_path.write_text(json.dumps(family, ensure_ascii=False, indent=2), encoding="utf-8")

    colors = sorted({c["canonical_color"] for c in family["children"]})
    print(f"\nSaved {out_path}")
    print(f"  Parent:   {parent_id} (PT={(family['parent'] or family['children'][0])['product_type']})")
    print(f"  Children: {len(family['children'])} SKUs across {len(colors)} color(s): {colors}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
