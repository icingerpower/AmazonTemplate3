#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Publishes the verified FR DRESS family (`P-CJLY3797031-DRESS` + 8 children) to:
  - BE (`AMEN7PMS3EDWL`, `fr_BE`, browse node `27903556031`) — using French copy
  - JP (`A1VC38T7YXB528`, `ja_JP`, browse node `2131498051`) — using native Japanese copy + integer JPY
Saves structured JSON snapshots (`DRESS-001-lolita-jsk-FILLEDNEW-{BE,JP}.json`) and runs live SP-API verification.
"""

from __future__ import annotations

import argparse
import copy
import json
import sys
import time
from pathlib import Path
from typing import Any, Dict, List

sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-scripts")
sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page")
from spapi_auth import MARKETPLACES, SpApiClient, load_credentials
from spapi_template_uploader import (
    fetch_ptd_schema,
    parse_workbook_to_spapi_rows,
    put_listing_item,
)

BATCH_DIR = Path("/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/01-lolita-jsk-dress")
FR_WORKBOOK = BATCH_DIR / "DRESS-001-lolita-jsk-FILLEDNEW-FR.xlsm"

BE_MP_ID = "AMEN7PMS3EDWL"
JP_MP_ID = "A1VC38T7YXB528"

# Verified native Japanese copy for CJLY3797031 (3-piece Princess Lolita JSK Dress Set)
JP_COPY = {
    "parent_title": "Pradize ロリータ プリンセス JSK ジャンパースカート 3点セット ノースリーブ レースヘッドドレス・取り外し可能ビッグバックリボン付き レディース",
    "color_map": {
        "PINK": ("ピンク", "パウダーピンク"),
        "BLUE": ("ブルー", "スカイブルー"),
    },
    "size_go": {"34": ("go_7", "S (7号)"), "36": ("go_9", "M (9号)"), "38": ("go_11", "L (11号)"), "40": ("go_13", "XL (13号)")},
    "bullets": [
        "🎀 華やかなプリンセスロリータJSK3点セット：甘ロリ・クラシカルロリータのお出かけ、お茶会、撮影会、イベント、パーティーにぴったりの上品で可憐なジャンパースカートセットです。",
        "✨ 充実の3点セット内容：①ノースリーブJSKワンピース（着丈約84〜86cmの均整な膝上フレアシルエット）、②お揃いのフリルレース＆サテンリボン付きヘッドドレス、③取り外し可能なビッグバックリボン（レース＆ミニリボン飾り付きロングテール2本）を保護ボックスに入れてお届けします。",
        "👗 繊細なディテールと美しいシルエット：フロント3連リボンとクロス編み上げ風コルセット身頃、アイボリーのフローラルレース肩フリル、リボン柄ジャカードサテン・刺繍レース・ドットチュールの重なりが気品あふれる仕上がりです。",
        "📏 快適なフィット感とサイズ展開：背面は伸縮性のあるシャーリング＋編み上げリボン仕様で、体型に合わせて優しくフィット（S〜XL展開）。※パニエ・靴下・靴は付属しません。",
        "🧼 お手入れ方法：100％ポリエステル素材（表地・裏地）。繊細なレースとリボンを美しく保つため、冷水での優しい手洗い・陰干しをおすすめします。",
    ],
    "description": (
        "Pradize ロリータ プリンセス JSK 3点セットは、甘美で気品あるバレエコア・スウィートロリータの世界観を体現したレディース用ジャンパースカートセットです。"
        "セット内容：（1）着丈約84〜86cmの均整な膝上フレアシルエットのノースリーブJSKワンピース（背面シャーリング＆編み上げリボン仕様、アイボリーレースの肩フリル、フロント3連リボン＆クロス編み上げ身頃、リボン柄ジャカードサテン×刺繍フローラルレース×ドットチュールスカート）、"
        "（2）お揃いのフリルレース＆サテンリボンカチューシャ型ヘッドドレス、"
        "（3）後ろウエストに付け外しできるお揃いカラーのビッグサテンリボン（レースとミニリボン装飾付きのスワローテイル風ロングリボン2本付き）。"
        "大切な衣装を守る保護ボックスに入れてお届けします（パニエ・靴下・シューズは別売）。素材：ポリエステル100％。お手入れ：手洗いのみ。"
    ),
    "keywords": "ロリータ ワンピース JSK ジャンパースカート 甘ロリ プリンセス ヘッドドレス バックリボン フリル レース チュール ノースリーブ お茶会 イベント 撮影 可愛い",
}


def remap_marketplace_and_lang(obj: Any, new_mp: str, new_lang: str) -> Any:
    if isinstance(obj, list):
        return [remap_marketplace_and_lang(x, new_mp, new_lang) for x in obj]
    if isinstance(obj, dict):
        out = {}
        for k, v in obj.items():
            if k == "marketplace_id":
                out[k] = new_mp
            elif k == "language_tag":
                out[k] = new_lang
            else:
                out[k] = remap_marketplace_and_lang(v, new_mp, new_lang)
        return out
    return obj


def _verify_live(client: SpApiClient, mp_code: str, sku: str) -> dict:
    resp = client.get_listing(mp_code, sku, included_data="summaries,issues,relationships")
    data = resp.json() if resp.status_code == 200 else {}
    sums = data.get("summaries") or [{}]
    errs = [i for i in (data.get("issues") or []) if i.get("severity") == "ERROR"]
    return {
        "asin": sums[0].get("asin", ""),
        "status": sums[0].get("status", []),
        "errors": errs,
    }


def publish_be(client: SpApiClient) -> int:
    print("\n================ PUBLISHING BE (AMEN7PMS3EDWL, fr_BE) ================", flush=True)
    fr_schema = fetch_ptd_schema(client, "FR", "DRESS")
    rows = parse_workbook_to_spapi_rows(FR_WORKBOOK, "FR", "fr_FR", fr_schema)
    be_rows: List[Dict[str, Any]] = []
    for row in rows:
        attrs = remap_marketplace_and_lang(copy.deepcopy(row["attributes"]), BE_MP_ID, "fr_BE")
        # Update browse node to BE Cocktail Dresses (27903556031)
        attrs["recommended_browse_nodes"] = [{"value": "27903556031", "marketplace_id": BE_MP_ID}]
        # Ensure variation_theme uses canonical SIZE/COLOR accepted by BE
        if "variation_theme" in attrs:
            attrs["variation_theme"] = [{"name": "SIZE/COLOR"}]
        # Remove CA/US-only cross-marketplace columns if present
        attrs.pop("manufacturer_contact_information", None)
        attrs.pop("supplier_package_type", None)
        be_rows.append({"sku": row["sku"], "is_parent": row["is_parent"], "product_type": "DRESS", "attributes": attrs})

    out_json = BATCH_DIR / "DRESS-001-lolita-jsk-FILLEDNEW-BE.json"
    out_json.write_text(json.dumps(be_rows, ensure_ascii=False, indent=2), encoding="utf-8")

    # Upload Parent first, then Children
    ordered = [r for r in be_rows if r["is_parent"]] + [r for r in be_rows if not r["is_parent"]]
    errors_total = 0
    for r in ordered:
        body = put_listing_item(client, "BE", r["sku"], "DRESS", r["attributes"], r["is_parent"])
        code = body.get("_http_status")
        issues = body.get("issues") or []
        errs = [i for i in issues if i.get("severity") == "ERROR"]
        warns = [i for i in issues if i.get("severity") == "WARNING"]
        print(f"  [BE PUT] {r['sku']:22s} ({'PARENT' if r['is_parent'] else 'CHILD '}): HTTP {code} status={body.get('status')} errors={len(errs)} warnings={len(warns)}", flush=True)
        for e in errs:
            print(f"    ERROR [{e.get('code')}] {e.get('attributeNames')}: {e.get('message')}", flush=True)
            errors_total += 1
        time.sleep(0.5)

    time.sleep(6.0)
    print("\n--- Live Verification on BE ---", flush=True)
    for r in ordered:
        v = _verify_live(client, "BE", r["sku"])
        print(f"  [BE VERIFY] {r['sku']:22s}: ASIN={v.get('asin','')} status={v.get('status',[])} async_errors={len(v.get('errors',[]))}", flush=True)
        for e in v.get("errors", [])[:3]:
            print(f"    ASYNC ERROR [{e.get('code')}] {e.get('attributeNames')}: {str(e.get('message',''))[:160]}", flush=True)
    return 0 if errors_total == 0 else 2


def publish_jp(client: SpApiClient) -> int:
    print("\n================ PUBLISHING JP (A1VC38T7YXB528, ja_JP) ================", flush=True)
    _, region, host, _ = MARKETPLACES["JP"]
    resolved_jp_sid = client.probe_account_seller_id(region, host)
    if resolved_jp_sid:
        client.creds.seller_ids[region] = resolved_jp_sid
    gtins = json.loads((BATCH_DIR / "gtins.json").read_text(encoding="utf-8"))
    img_urls = json.loads((BATCH_DIR / "image_urls.json").read_text(encoding="utf-8"))
    spec = json.loads((BATCH_DIR / "gs1_variations_spec.json").read_text(encoding="utf-8"))

    spu = "CJLY3797031"
    parent_sku = f"P-{spu}-DRESS"
    jpy_price = 9400
    jpy_list_price = 11100

    base_bullets = [{"value": b, "language_tag": "ja_JP", "marketplace_id": JP_MP_ID} for b in JP_COPY["bullets"]]
    base_desc = [{"value": JP_COPY["description"], "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}]
    base_kw = [{"value": JP_COPY["keywords"], "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}]

    jp_rows: List[Dict[str, Any]] = []

    # Parent row
    parent_attrs: Dict[str, Any] = {
        "item_name": [{"value": JP_COPY["parent_title"], "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
        "brand": [{"value": "Pradize", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
        "recommended_browse_nodes": [{"value": "2131498051", "marketplace_id": JP_MP_ID}],
        "product_description": base_desc,
        "bullet_point": base_bullets,
        "generic_keyword": base_kw,
        "fabric_type": [{"value": "ポリエステル100%", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
        "parentage_level": [{"value": "parent", "marketplace_id": JP_MP_ID}],
        "variation_theme": [{"name": "COLOR/SIZE"}],
        "country_of_origin": [{"value": "CN", "marketplace_id": JP_MP_ID}],
        "batteries_required": [{"value": False, "marketplace_id": JP_MP_ID}],
        "department": [{"value": "レディース", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
        "target_gender": [{"value": "female", "marketplace_id": JP_MP_ID}],
        "age_range_description": [{"value": "大人", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
        "supplier_declared_dg_hz_regulation": [{"value": "not_applicable", "marketplace_id": JP_MP_ID}],
    }
    jp_rows.append({"sku": parent_sku, "is_parent": True, "product_type": "DRESS", "attributes": parent_attrs})

    # 8 Child rows
    for var in spec["variations"]:
        key = var["key"]
        color_en = var["color_en"]
        size_fr = var["size_fr"]
        child_sku = f"{spu}-{color_en}-{size_fr}"
        std_color_jp, desc_color_jp = JP_COPY["color_map"][color_en]
        sz_enum, sz_disp = JP_COPY["size_go"][size_fr]
        gtin14 = gtins[key]["gtin14"]
        ean13 = gtins[key]["ean13"]

        child_title = f"{JP_COPY['parent_title']} ({desc_color_jp}, {sz_disp})"
        attrs: Dict[str, Any] = {
            "item_name": [{"value": child_title, "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "brand": [{"value": "Pradize", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "externally_assigned_product_identifier": [{"type": "ean", "value": ean13, "marketplace_id": JP_MP_ID}],
            "recommended_browse_nodes": [{"value": "2131498051", "marketplace_id": JP_MP_ID}],
            "model_number": [{"value": spu, "marketplace_id": JP_MP_ID}],
            "model_name": [{"value": spu, "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "part_number": [{"value": spu, "marketplace_id": JP_MP_ID}],
            "manufacturer": [{"value": "Yancheng District Guangfang Department Store", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "condition_type": [{"value": "new_new", "marketplace_id": JP_MP_ID}],
            "list_price": [{"currency": "JPY", "value": jpy_list_price, "marketplace_id": JP_MP_ID}],
            "fulfillment_availability": [{"fulfillment_channel_code": "AMAZON_JP"}],
            "purchasable_offer": [
                {
                    "currency": "JPY",
                    "audience": "ALL",
                    "marketplace_id": JP_MP_ID,
                    "our_price": [{"schedule": [{"value_with_tax": jpy_price}]}],
                }
            ],
            "product_description": base_desc,
            "bullet_point": base_bullets,
            "generic_keyword": base_kw,
            "department": [{"value": "レディース", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "target_gender": [{"value": "female", "marketplace_id": JP_MP_ID}],
            "age_range_description": [{"value": "大人", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "apparel_size": [
                {
                    "size_system": "as7",
                    "size_class": "numeric_go",
                    "size": sz_enum,
                    "body_type": "regular",
                    "marketplace_id": JP_MP_ID,
                }
            ],
            "special_size_type": [{"value": "標準", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "distribution_designation": [{"value": "default", "marketplace_id": JP_MP_ID}],
            "is_exclusive_product": [{"value": False, "marketplace_id": JP_MP_ID}],
            "fabric_type": [{"value": "ポリエステル100%", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "outer": [{"material": [{"value": "ポリエステル", "language_tag": "ja_JP"}], "marketplace_id": JP_MP_ID}],
            "inner": [{"material": [{"value": "ポリエステル", "language_tag": "ja_JP"}], "marketplace_id": JP_MP_ID}],
            "care_instructions": [{"value": "手洗いのみ", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "color": [{"value": desc_color_jp, "standardized_values": [std_color_jp], "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "sleeve": [{"type": [{"value": "ノースリーブ", "language_tag": "ja_JP"}], "marketplace_id": JP_MP_ID}],
            "closure": [{"type": [{"value": "プルオン", "language_tag": "ja_JP"}], "marketplace_id": JP_MP_ID}],
            "neck": [{"neck_style": [{"value": "スクエアネック", "language_tag": "ja_JP"}], "marketplace_id": JP_MP_ID}],
            "style": [{"value": "ロリータ", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "item_length_description": [{"value": "ひざ丈", "language_tag": "ja_JP", "marketplace_id": JP_MP_ID}],
            "parentage_level": [{"value": "child", "marketplace_id": JP_MP_ID}],
            "child_parent_sku_relationship": [{"child_relationship_type": "variation", "parent_sku": parent_sku, "marketplace_id": JP_MP_ID}],
            "variation_theme": [{"name": "COLOR/SIZE"}],
            "country_of_origin": [{"value": "CN", "marketplace_id": JP_MP_ID}],
            "batteries_required": [{"value": False, "marketplace_id": JP_MP_ID}],
            "supplier_declared_dg_hz_regulation": [{"value": "not_applicable", "marketplace_id": JP_MP_ID}],
            "item_package_dimensions": [
                {
                    "length": {"value": 32, "unit": "centimeters"},
                    "width": {"value": 24, "unit": "centimeters"},
                    "height": {"value": 10, "unit": "centimeters"},
                    "marketplace_id": JP_MP_ID,
                }
            ],
            "item_package_weight": [{"value": 950, "unit": "grams", "marketplace_id": JP_MP_ID}],
        }

        # 6 verified icinger.fr images
        base_img_prefix = f"{spu}-{color_en}-34"
        attrs["main_product_image_locator"] = [{"media_location": img_urls[f"{base_img_prefix}.jpg"]["url"], "marketplace_id": JP_MP_ID}]
        for idx_s, suf in enumerate(("-02.jpg", "-03.jpg", "-04.jpg", "-05.jpg", "-06.jpg"), start=1):
            attrs[f"other_product_image_locator_{idx_s}"] = [{"media_location": img_urls[f"{base_img_prefix}{suf}"]["url"], "marketplace_id": JP_MP_ID}]

        jp_rows.append({"sku": child_sku, "is_parent": False, "product_type": "DRESS", "attributes": attrs})

    out_json = BATCH_DIR / "DRESS-001-lolita-jsk-FILLEDNEW-JP.json"
    out_json.write_text(json.dumps(jp_rows, ensure_ascii=False, indent=2), encoding="utf-8")

    errors_total = 0
    for r in jp_rows:
        body = put_listing_item(client, "JP", r["sku"], "DRESS", r["attributes"], r["is_parent"])
        code = body.get("_http_status")
        issues = body.get("issues") or []
        errs = [i for i in issues if i.get("severity") == "ERROR"]
        warns = [i for i in issues if i.get("severity") == "WARNING"]
        top_errs = body.get("errors") or []
        print(f"  [JP PUT] {r['sku']:22s} ({'PARENT' if r['is_parent'] else 'CHILD '}): HTTP {code} status={body.get('status')} errors={len(errs)+len(top_errs)} warnings={len(warns)}", flush=True)
        for e in top_errs:
            print(f"    API ERROR [{e.get('code')}]: {e.get('message')}", flush=True)
            errors_total += 1
        for e in errs:
            print(f"    ERROR [{e.get('code')}] {e.get('attributeNames')}: {e.get('message')}", flush=True)
            errors_total += 1
        time.sleep(0.5)

    time.sleep(6.0)
    print("\n--- Live Verification on JP ---", flush=True)
    for r in jp_rows:
        v = _verify_live(client, "JP", r["sku"])
        print(f"  [JP VERIFY] {r['sku']:22s}: ASIN={v.get('asin','')} status={v.get('status',[])} async_errors={len(v.get('errors',[]))}", flush=True)
        for e in v.get("errors", [])[:3]:
            print(f"    ASYNC ERROR [{e.get('code')}] {e.get('attributeNames')}: {str(e.get('message',''))[:160]}", flush=True)
    return 0 if errors_total == 0 else 2


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mp", choices=["BE", "JP", "ALL"], default="ALL")
    args = ap.parse_args()
    client = SpApiClient(load_credentials())
    rc = 0
    if args.mp in ("BE", "ALL"):
        rc |= publish_be(client)
    if args.mp in ("JP", "ALL"):
        rc |= publish_jp(client)
    return rc


if __name__ == "__main__":
    sys.exit(main())
