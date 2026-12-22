#!/usr/bin/env python3
"""Offline unit tests for the mena-translate-listings pipeline."""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

SKILL_DIR = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(SKILL_DIR))
sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-scripts")

import build_manifest
import build_mena_payload
import extract_family
import spapi_auth
import translate_mena
import upload_and_verify


class TestMenaPipeline(unittest.TestCase):
    def test_spapi_auth_per_account_mena_regions(self):
        self.assertEqual(spapi_auth.MARKETPLACES["AE"][1], "AE")
        self.assertEqual(spapi_auth.MARKETPLACES["AE"][2], "sellingpartnerapi-eu.amazon.com")
        self.assertEqual(spapi_auth.MARKETPLACES["AE"][3], "en_AE")
        self.assertEqual(spapi_auth.MARKETPLACES["SA"][1], "SA")
        self.assertEqual(spapi_auth.MARKETPLACES["SA"][2], "sellingpartnerapi-eu.amazon.com")
        self.assertEqual(spapi_auth.MARKETPLACES["SA"][3], "ar_AE")

    def test_mena_sanitizer_and_linter(self):
        raw = "Sexy Stripper Pole Dance Heels — 12 cm – Party"
        sanitized = translate_mena.sanitize_mena_text(raw)
        self.assertNotIn("—", sanitized)
        self.assertNotIn("–", sanitized)
        self.assertNotIn("stripper", sanitized.lower())
        self.assertNotIn("sexy", sanitized.lower())
        self.assertNotIn("pole dance", sanitized.lower())

        # Arabic UTF-8 byte trim must stay strictly <= 249 bytes
        long_ar = " ".join(["جلابية", "عباية", "نسائية", "فستان", "شرقي", "محتشم"] * 12)
        trimmed = translate_mena.trim_utf8_bytes(long_ar, 245)
        self.assertLessEqual(len(trimmed.encode("utf-8")), 245)
        self.assertGreater(len(trimmed), 20)

        good_ar = {
            "title": "جلابية نسائية أنيقة باللون البيج والأسود",
            "color": "بيج وأسود",
            "bullets": ["نقطة ١", "نقطة ٢", "نقطة ٣", "نقطة ٤", "نقطة ٥"],
            "description": "وصف متكامل للجلابية النسائية المحتشمة.",
            "keywords": trimmed,
        }
        self.assertEqual(translate_mena.lint_translation_block(good_ar, "ar_AE", is_parent=False), [])

        bad_ar = dict(good_ar, title="English title only")
        errs = translate_mena.lint_translation_block(bad_ar, "ar_AE", is_parent=False, brand="Musuly")
        self.assertTrue(any("no Arabic" in e for e in errs))

        mixed_ar = dict(good_ar, bullets=["نقطة ١", "faldة متدفقة", "نقطة ٣", "نقطة ٤", "نقطة ٥"])
        errs_mix = translate_mena.lint_translation_block(mixed_ar, "ar_AE", is_parent=False, brand="Musuly")
        self.assertTrue(any("mixed Latin+Arabic" in e for e in errs_mix))

        # Brand name Musuly is allowed inside Arabic title
        brand_ar = dict(good_ar, title="Musuly جلابية نسائية أنيقة باللون البيج والأسود")
        self.assertEqual(translate_mena.lint_translation_block(brand_ar, "ar_AE", is_parent=False, brand="Musuly"), [])

    def test_price_conversion_matches_fillerprice(self):
        # 25.99 EUR * 3.9920 = 103.75 -> 103.99 AED
        self.assertEqual(build_mena_payload.convert_eur_price(25.99, "AE"), 103.99)
        # 25.99 EUR * 4.0763 = 105.94 -> 105.99 SAR
        self.assertEqual(build_mena_payload.convert_eur_price(25.99, "SA"), 105.99)

    def test_bilingual_fba_only_payload_compilation(self):
        fake_schema = {
            "$defs": {"language_tag": {"enum": ["ar_AE", "en_AE"]}},
            "required": ["brand", "item_name", "bullet_point", "product_description", "country_of_origin"],
            "properties": {
                "parentage_level": {"items": {"properties": {"value": {"enum": ["parent", "child"]}}}},
                "child_parent_sku_relationship": {"items": {"properties": {"parent_sku": {"type": "string"}}}},
                "variation_theme": {"items": {"properties": {"name": {"enum": ["SIZE/COLOR"]}}}},
                "brand": {"items": {"properties": {"value": {"type": "string"}, "language_tag": {"type": "string"}}}},
                "item_name": {"items": {"properties": {"value": {"type": "string"}, "language_tag": {"type": "string"}}}},
                "product_description": {"items": {"properties": {"value": {"type": "string"}, "language_tag": {"type": "string"}}}},
                "bullet_point": {"items": {"properties": {"value": {"type": "string"}, "language_tag": {"type": "string"}}}},
                "generic_keyword": {"items": {"properties": {"value": {"type": "string"}, "language_tag": {"type": "string"}}}},
                "color": {"items": {"properties": {"value": {"type": "string"}, "language_tag": {"type": "string"}}}},
                "externally_assigned_product_identifier": {"items": {"properties": {"type": {"type": "string"}, "value": {"type": "string"}}}},
                "merchant_suggested_asin": {"items": {"properties": {"value": {"type": "string"}}}},
                "recommended_browse_nodes": {"items": {"properties": {"value": {"type": "string"}}}},
                "apparel_size": {
                    "items": {
                        "properties": {
                            "size_system": {"enum": ["as4"]},
                            "size_class": {"enum": ["numeric", "alpha"]},
                            "size": {"enum": ["numeric_36", "numeric_38", "numeric_40", "numeric_42"]},
                            "body_type": {"enum": ["regular"]},
                            "height_type": {"enum": ["regular"]},
                        }
                    }
                },
                "department": {"items": {"properties": {"value": {"anyOf": [{"type": "string"}, {"type": "string", "enum": ["womens", "mens"]}]}}}},
                "special_size_type": {"items": {"properties": {"value": {"anyOf": [{"type": "string"}, {"type": "string", "enum": ["Standard", "Plus Size"]}]}}}},
                "weave_type": {"items": {"properties": {"value": {"anyOf": [{"type": "string"}, {"type": "string", "enum": ["Plain", "Twill"]}]}}}},
                "item_length_description": {"items": {"properties": {"value": {"anyOf": [{"type": "string"}, {"type": "string", "enum": ["Maxi", "Midi"]}]}}}},
                "outer": {"items": {"properties": {"material": {"items": {"properties": {"value": {"anyOf": [{"type": "string"}, {"type": "string", "enum": ["Polyester", "Rayon"]}]}}}}}}},
                "model_name": {"items": {"properties": {"value": {"type": "string"}}}},
                "care_instructions": {"items": {"properties": {"value": {"anyOf": [{"type": "string"}, {"type": "string", "enum": ["Hand Wash Only", "Machine Wash"]}]}}}},
                "style": {"items": {"properties": {"value": {"anyOf": [{"type": "string"}, {"type": "string", "enum": ["Kaftan", "Kimono"]}]}}}},
                "closure": {"items": {"properties": {"type": {"items": {"properties": {"value": {"anyOf": [{"type": "string"}, {"type": "string", "enum": ["Pull On", "Zipper"]}]}}}}}}},
                "main_product_image_locator": {"items": {"properties": {"media_location": {"type": "string"}}}},
                "other_product_image_locator_1": {"items": {"properties": {"media_location": {"type": "string"}}}},
                "fulfillment_availability": {"items": {"properties": {"fulfillment_channel_code": {"type": "string"}}}},
                "purchasable_offer": {"items": {"properties": {"currency": {"enum": ["SAR", "AED"]}}}},
                "list_price": {"items": {"properties": {"currency": {"enum": ["SAR", "AED"]}}}},
                "condition_type": {"items": {"properties": {"value": {"enum": ["new_new"]}}}},
                "target_gender": {"items": {"properties": {"value": {"enum": ["female", "male"]}}}},
                "age_range_description": {"items": {"properties": {"value": {"type": "string"}}}},
                "country_of_origin": {"items": {"properties": {"value": {"enum": ["CN"]}}}},
                "batteries_required": {"items": {"properties": {"value": {"type": "boolean"}}}},
                "supplier_declared_dg_hz_regulation": {"items": {"properties": {"value": {"enum": ["not_applicable"]}}}},
            },
        }
        family = {
            "parent": {
                "sku": "P-DJELLA-CJLY1285374",
                "is_parent": True,
                "product_type": "DRESS",
                "variation_theme": "SIZE/COLOR",
                "brand": "Musuly",
                "country_of_origin": "CN",
                "target_gender": "female",
            },
            "children": [
                {
                    "sku": "CJLY150038803CX",
                    "is_parent": False,
                    "asin": "B0CDXVFF3B",
                    "product_type": "DRESS",
                    "brand": "Musuly",
                    "canonical_color": "Beige and black",
                    "eu_size_display": "38",
                    "letter_size": "L",
                    "gtin": "03666412019879",
                    "gtin_type": "gtin",
                    "base_eur_price": 25.99,
                    "images": ["https://m.media-amazon.com/images/I/61i0GrjHjvL.jpg", "https://m.media-amazon.com/images/I/img2.jpg"],
                    "target_gender": "female",
                    "country_of_origin": "CN",
                }
            ],
        }
        trans = {
            "parent": {
                "en_AE": {"title": "Musuly Women Djellaba", "bullets": ["B1", "B2", "B3", "B4", "B5"], "description": "Desc EN", "keywords": "djellaba women"},
                "ar_AE": {"title": "جلابية نسائية موسولي", "bullets": ["١", "٢", "٣", "٤", "٥"], "description": "وصف عربي", "keywords": "جلابية نسائية"},
            },
            "colors": {
                "Beige and black": {
                    "en_AE": {"title": "Musuly Beige Black Djellaba", "color": "Beige and Black", "bullets": ["B1", "B2", "B3", "B4", "B5"], "description": "Desc EN", "keywords": "djellaba beige"},
                    "ar_AE": {"title": "جلابية بيج وأسود", "color": "بيج وأسود", "bullets": ["١", "٢", "٣", "٤", "٥"], "description": "وصف", "keywords": "جلابية بيج"},
                }
            },
            "children_titles": {
                "CJLY150038803CX": {
                    "en_AE": "Musuly Beige Black Djellaba (L = EU 38)",
                    "ar_AE": "جلابية بيج وأسود (مقاس L = أوروبي 38)",
                }
            },
        }

        for mp_code, expected_cur in (("SA", "SAR"), ("AE", "AED")):
            payloads = build_mena_payload.compile_family_payloads(family, trans, mp_code, fake_schema, "16667335031")
            self.assertEqual(len(payloads), 2)
            p_row, c_row = payloads[0], payloads[1]
            # Parent must NOT have merchant_suggested_asin or fulfillment_availability
            self.assertNotIn("merchant_suggested_asin", p_row["attributes"])
            self.assertNotIn("fulfillment_availability", p_row["attributes"])
            self.assertEqual(p_row["requirements"], "LISTING_PRODUCT_ONLY")

            # Child must be FBA ONLY (AMAZON_EU), single marketplace language (en_AE on AE, ar_AE on SA — no 100720!),
            # as4 size matching (DE 38 -> FR/as4 numeric_40) + body_type/height_type (no 99022), + all 9 DRESS attrs.
            expected_lang = "ar_AE" if mp_code == "SA" else "en_AE"
            c_attrs = c_row["attributes"]
            self.assertEqual(c_attrs["fulfillment_availability"][0]["fulfillment_channel_code"], "AMAZON_EU")
            self.assertEqual({x["language_tag"] for x in c_attrs["item_name"]}, {expected_lang})
            self.assertEqual({x["language_tag"] for x in c_attrs["bullet_point"]}, {expected_lang})
            self.assertEqual(len(c_attrs["bullet_point"]), 5)
            self.assertNotIn("secondary_patches", c_row)
            self.assertEqual(c_attrs["merchant_suggested_asin"][0]["value"], "B0CDXVFF3B")
            self.assertEqual(c_attrs["externally_assigned_product_identifier"][0]["value"], "03666412019879")
            self.assertEqual(c_attrs["apparel_size"][0]["size"], "numeric_40")
            self.assertEqual(c_attrs["apparel_size"][0]["size_system"], "as4")
            if mp_code == "SA":
                self.assertIn("أوروبي 40", c_attrs["item_name"][0]["value"])
            else:
                self.assertIn("EU 40", c_attrs["item_name"][0]["value"])
            self.assertEqual(c_attrs["apparel_size"][0]["body_type"], "regular")
            self.assertEqual(c_attrs["apparel_size"][0]["height_type"], "regular")
            for req_k in ("department", "special_size_type", "weave_type", "item_length_description", "outer", "model_name", "care_instructions", "style", "closure"):
                self.assertIn(req_k, c_attrs)
            self.assertEqual(c_attrs["purchasable_offer"][0]["currency"], expected_cur)

    def test_eligibility_and_local_csv_order_merge(self):
        # Sexydel (2021, 0 sales in 3y) -> SKIPPED
        ok, _ = build_manifest.evaluate_family_eligibility("SHOES_HEELS_BOOTS", "2021-05-11", 0, 0, "2024-12-09")
        self.assertFalse(ok)
        # Old shoe rescued by Year-3 CSV sale -> KEPT
        ok, _ = build_manifest.evaluate_family_eligibility("SHOES_HEELS_BOOTS", "2021-05-11", 0, 1, "2024-12-09")
        self.assertTrue(ok)
        # Recent shoe (<2y) with 0 sales -> KEPT
        ok, _ = build_manifest.evaluate_family_eligibility("SHOES_HEELS_BOOTS", "2025-05-01", 0, 0, "2024-12-09")
        self.assertTrue(ok)
        # Burkini with 3 sales in 12m -> KEPT; with 2 -> SKIPPED
        self.assertTrue(build_manifest.evaluate_family_eligibility("BURKINI", "2025-05-01", 3, 3, "2024-12-09")[0])
        self.assertFalse(build_manifest.evaluate_family_eligibility("BURKINI", "2025-05-01", 2, 10, "2024-12-09")[0])

        # Local CSV order parser skips canceled & MCF and deduplicates order-item
        with tempfile.TemporaryDirectory() as td:
            csv_file = Path(td) / "orders_2024.tsv"
            csv_file.write_text(
                "amazon-order-id\tpurchase-date\torder-status\tsales-channel\tsku\tasin\tquantity\n"
                "ORD-1\t2024-03-10T10:00:00Z\tShipped\tAmazon.fr\tSKU-OLD\tB000OLD1\t2\n"
                "ORD-1\t2024-03-10T10:00:00Z\tShipped\tAmazon.fr\tSKU-OLD\tB000OLD1\t2\n"
                "ORD-2\t2024-04-10T10:00:00Z\tCancelled\tAmazon.fr\tSKU-CAN\tB000CAN1\t5\n"
                "ORD-3\t2024-05-10T10:00:00Z\tShipped\tNon-Amazon\tSKU-MCF\tB000MCF1\t3\n"
                "ORD-4\t2022-01-10T10:00:00Z\tShipped\tAmazon.fr\tSKU-ANCIENT\tB000ANC1\t1\n",
                encoding="utf-8",
            )
            a3, s3, a12, s12 = build_manifest.parse_local_orders_csvs([csv_file], "2023-12-09", "2025-12-09")
            self.assertEqual(a3["B000OLD1"], 2)  # deduplicated
            self.assertEqual(a3["B000CAN1"], 0)  # canceled skipped
            self.assertEqual(a3["B000MCF1"], 0)  # Non-Amazon skipped
            self.assertEqual(a3["B000ANC1"], 0)  # older than 3y skipped
            self.assertEqual(a12["B000OLD1"], 0) # 2024-03 is outside 12m

            # Economics CSV with MM/DD/YYYY date format & MSKU / Units sold
            econ_file = Path(td) / "2025-04-economics-eu.csv"
            econ_file.write_text(
                "Amazon store,Start date,End date,ASIN,MSKU,Units sold\n"
                "FR,04/01/2025,04/30/2025,B000ECON1,SKU-ECON,4\n"
                "FR,04/01/2025,04/30/2025,B000ZERO1,SKU-ZERO,0\n",
                encoding="utf-8",
            )
            ea3, es3, ea12, _ = build_manifest.parse_local_orders_csvs([econ_file], "2023-12-09", "2025-12-09")
            self.assertEqual(ea3["B000ECON1"], 4)
            self.assertEqual(es3["sku-econ"], 4)
            self.assertEqual(ea3["B000ZERO1"], 0)
            self.assertEqual(ea12["B000ECON1"], 0)

    def test_merge_sku_records_prefers_de_eu_dress_size(self):
        per_mp = {
            "FR": {
                "summaries": [{"asin": "B0CDXVFF3B", "productType": "DRESS", "createdDate": "2023-08-07T00:00:00Z"}],
                "attributes": {
                    "item_name": [{"value": "Djellaba FR (L=40)"}],
                    "apparel_size": [{"size": "numeric_40", "size_system": "as4"}],
                    "bullet_point": [{"value": f"B{i}"} for i in range(5)],
                    "brand": [{"value": "Musuly"}],
                },
                "offers": [{"offerType": "B2C", "price": {"amount": "25.99", "currencyCode": "EUR"}}],
            },
            "DE": {
                "summaries": [{"asin": "B0CDXVFF3B", "productType": "DRESS"}],
                "attributes": {
                    "item_name": [{"value": "Djellaba DE (L=38)"}],
                    "apparel_size": [{"size": "numeric_38", "size_system": "as3"}],
                },
            },
            "UK": {
                "summaries": [{"asin": "B0CDXVFF3B", "productType": "DRESS"}],
                "attributes": {
                    "color": [{"value": "Beige and black"}],
                    "apparel_size": [{"size": "numeric_12", "size_system": "as8"}],
                },
            },
        }
        merged = extract_family.merge_sku_records("CJLY150038803CX", per_mp, is_parent=False)
        self.assertEqual(merged["eu_size_display"], "38")  # DE scale, NOT FR 40 or UK 12!
        self.assertEqual(merged["letter_size"], "L")
        self.assertEqual(merged["canonical_color"], "Beige and black")
        self.assertEqual(merged["base_eur_price"], 25.99)
        self.assertEqual(len(merged["bullets_by_mp"]["FR"]), 5)

    def test_us_as1_to_as4_and_single_language_invariant(self):
        # US-only swimwear child (as1: numeric_6) must map to as4: numeric_38 (+32)
        schema_sw = {
            "properties": {
                "shapewear_size": {
                    "items": {
                        "properties": {
                            "size_system": {"enum": ["as4"]},
                            "size_class": {"enum": ["numeric"]},
                            "size": {"enum": ["numeric_36", "numeric_38", "numeric_40"]},
                            "body_type": {"enum": ["regular"]},
                            "height_type": {"enum": ["regular"]},
                        }
                    }
                }
            }
        }
        child_us = {
            "sku": "CJYD210612408HS",
            "target_gender": "female",
            "sizes_by_mp": {"US": {"size_system": "as1", "size": "numeric_6", "size_class": "numeric"}},
        }
        comp, val = build_mena_payload._build_composite_size(
            child_us, "A2VIGQ35RCS4UG", schema_sw["properties"]
        )
        self.assertEqual(comp, "shapewear_size")
        self.assertEqual(val[0]["size_system"], "as4")
        self.assertEqual(val[0]["size"], "numeric_38")

        # APPAREL fallback `size` must emit ar_AE on SA (never hardcoded en_AE)
        schema_app = {"properties": {"size": {"items": {"properties": {"value": {"type": "string"}}}}}}
        child_app = {"sku": "CJYD196842503CX", "letter_size": "XL", "sizes_by_mp": {}}
        comp_a, val_a = build_mena_payload._build_composite_size(
            child_app, "A17E79C6D8DWNP", schema_app["properties"]
        )
        self.assertEqual(comp_a, "size")
        self.assertEqual(val_a[0]["language_tag"], "ar_AE")

        # Recursive sanitizer forces single marketplace language_tag everywhere
        nested = {"a": [{"language_tag": "en_AE", "value": "x"}], "b": [{"inner": [{"language_tag": "en_AE"}]}]}
        build_mena_payload._enforce_single_language_tag(nested, "ar_AE")
        self.assertEqual(nested["a"][0]["language_tag"], "ar_AE")
        self.assertEqual(nested["b"][0]["inner"][0]["language_tag"], "ar_AE")

    def test_error_8541_auto_alignment(self):
        # 1. Text attribute (item_name on SA BOOT)
        item = {
            "marketplace": "SA",
            "marketplace_id": "A17E79C6D8DWNP",
            "is_parent": False,
            "language_tag": "ar_AE",
            "attributes": {
                "item_name": [{"value": "old title", "language_tag": "ar_AE", "marketplace_id": "A17E79C6D8DWNP"}],
                "shapewear_size": [{"size_system": "as4", "size_class": "numeric", "size": "numeric_6", "marketplace_id": "A17E79C6D8DWNP"}],
            },
        }
        issues = [
            {
                "severity": "ERROR",
                "code": "8541",
                "attributeNames": ["item_name"],
                "message": "The following listing attribute value(s) conflict with Amazon catalog value(s): 'item_name' (Merchant [ar_AE: \"old title\"] / Amazon [ar_AE: \"برادايز حذاء برقبة عالية\"])",
            },
            {
                "severity": "ERROR",
                "code": "8541",
                "attributeNames": ["shapewear_size"],
                "message": "The following listing attribute value(s) conflict with Amazon catalog value(s): 'shapewear_size' (Merchant [as4: \"numeric_6\"] / Amazon [as4: \"numeric_38\"])",
            },
        ]
        changed, notes = upload_and_verify.auto_fix_from_issues(item, issues, {"properties": {}}, "")
        self.assertTrue(changed)
        self.assertEqual(item["attributes"]["item_name"][0]["value"], "برادايز حذاء برقبة عالية")
        self.assertEqual(item["attributes"]["shapewear_size"][0]["size"], "numeric_38")
        self.assertEqual(len(notes), 2)


if __name__ == "__main__":
    unittest.main()
