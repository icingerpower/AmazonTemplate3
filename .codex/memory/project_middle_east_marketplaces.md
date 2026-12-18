---
name: project-middle-east-marketplaces
description: "Amazon Saudi Arabia (SA) and United Arab Emirates (AE) support — per-account AE/SA LWA tokens & Seller IDs, isolated FBA pools, EU sizing, Arabic/English locales, and EU-only GSPR"
metadata:
  node_type: memory
  type: project
---

Amazon UAE (`AE`, `A2VIGQ35RCS4UG`, `Amazon.ae`, `AED`) and Amazon Saudi Arabia (`SA`, `A17E79C6D8DWNP`, `Amazon.sa`, `SAR`) are registered in `AmazonMarketplace` under `Region::MiddleEast` on the EU SP-API host (`sellingpartnerapi-eu.amazon.com` / `eu-west-1`).

- **Credentials & Reports (SUPERSEDED 2026-12-09 for live account):** The original assumption that `AE` and `SA` share `AmazonApi/eu/sellerId` (`A4ULFPTF5ZHJH`) + `AmazonApi/eu/lwaRefreshToken` was disproved by live `/sellers/v1/marketplaceParticipations` + Row 1 `contributorId` in downloaded Seller Central templates (`92-kitten-heels-closed`):
  - `EU` = `A4ULFPTF5ZHJH` (participating: `FR, DE, IT, ES, GB, NL, SE, PL, BE, IE, TR` only)
  - `AE` (`A2VIGQ35RCS4UG`) = **`A2M9G5XGXEXSYW`** (separate account → needs `AmazonApi/ae/lwaRefreshToken` + `ae\sellerId`)
  - `SA` (`A17E79C6D8DWNP`) = **`AUCP1LWI9M3D1`** (separate account → needs `AmazonApi/sa/lwaRefreshToken` + `sa\sellerId`)
  - All three use host `sellingpartnerapi-eu.amazon.com`, but calling `AE` or `SA` with the EU refresh token returns HTTP 403 `Unauthorized`. Both `ai-scripts/spapi_auth.py` and the C++ app (`SettingsTable`, `PaneSettings` Settings -> Amazon UI, `AmazonMarketplace::lwaRegionKey()`, `AmazonCatalogApi`, `AmazonPricingApi`, `AmazonAplusApi`, `AmazonWarningsApi`, `AmazonPricingRepository`, `AmazonSalesChannel`) now route `AE` and `SA` to per-account `"AE"` and `"SA"` credential slots (`AmazonApi/ae/lwaRefreshToken`, `AmazonApi/sa/lwaRefreshToken` in OS keyring; `ae\sellerId`, `sa\sellerId` in `settings.ini`).
- **SP-API `language_tag` Rule on `SA` & `AE` (VERIFIED LIVE 2026-12-14 against zero-error live listings):**
  - **AE (`A2VIGQ35RCS4UG`)**: ALL language-tagged attributes MUST be **`en_AE` ONLY**.
  - **SA (`A17E79C6D8DWNP`)**: ALL language-tagged attributes MUST be **`ar_AE` ONLY** (with Arabic title, bullets, description, keywords, color; `ar_SA` returns `ERROR 100720`). Amazon SA automatically populates the `en_AE` English catalog storefront view from the `ar_AE` listing.
  - **CRITICAL:** NEVER send BOTH `en_AE` and `ar_AE` on the same SKU (not in one `PUT`, and not even via a follow-up `PATCH`!) — Amazon's async backend rejects mixed-language SKUs with `ERROR 100720` (`ATTRIBUTE_SUPPRESSED`), which clears only after `DELETE` + clean single-language `PUT`.
  - **SA `DRESS` `allOf` quirk:** Keep `age_range_description = "Adult"` (tagged `ar_AE`) + `body_type = "regular"` + `height_type = "regular"` on `apparel_size` — Arabic `"بالغ"` breaks Amazon's `allOf[9]/[10]` rule (which only lists `["Adult", "Adulte", "Adulto", ...]`).
- **AE/SA `DRESS` Schema Sizing & Required Fields (VERIFIED LIVE 2026-12-09):**
  - `DRESS` `apparel_size.size_system` on AE and SA is `as4` (= FR/ES/BE numeric scale `numeric_36..numeric_46`, NOT DE `as3` `numeric_34..44`; sending `as3` numbers causes `ERROR 8541` on existing global ASINs).
  - `apparel_size` on AE/SA `DRESS` REQUIRES `body_type: "regular"` and `height_type: "regular"` (`ERROR 99022` without them).
  - Conditionally required `DRESS` attributes enforced by AE/SA `VALIDATION_PREVIEW`: `department`, `special_size_type`, `weave_type`, `item_length_description`, `outer`, `model_name`, `care_instructions`, `style`, plus `closure` (SA).
  - Verified AE/SA browse nodes (live Catalog API): `DRESS` Arabic Dresses (`AE 15844133031` / `SA 21034525031`), Abayas (`AE 12066263031` / `SA 21034520031`), `SWIMWEAR` Modest Swimwear (`AE 15242320031` / `SA 21034531031`), `ROBE` Men's Thobes & Dishdasha (`AE 15242322031` / `SA 67526360031`), `BOOT` (`AE 11996237031` / `SA 16667329031`), `SHOES` Pumps (`AE 11996239031` / `SA 16667335031`), `SANDAL` (`AE 11996241031` / `SA 16667332031`).
- **Brand Registry Per-Account Authorization:** Because `AE` (`A2M9G5XGXEXSYW`) and `SA` (`AUCP1LWI9M3D1`) are separate Merchant Tokens from EU (`A4ULFPTF5ZHJH`), Amazon Brand Registry must link both Merchant Tokens to `Musuly` and `Pradize` — otherwise AE/SA Listings Items returns `5461` (new ASIN) / `5995` (existing ASIN) and `/listings/2021-08-01/restrictions` reports `APPROVAL_REQUIRED`.
- **Isolated FBA Pools:** `AmazonMarketplace::sharesMainlandEuFbaPool()` returns `false` for `AE`, `SA`, and `GB`. `AmazonInventoryApi` and `AmazonPricingRepository` keep `AE` and `SA` FBA inventory pools separate from the mainland EU pool (`"eu-mainland"`).
- **GSPR Strictly EU-Only:** `AmazonMarketplace::europeanUnion()` excludes `AE`, `SA`, and `GB`. Do not include `AE` or `SA` in `PaneGspr` or EU compliance workflows.
- **Exchange Rates:** ECB XML does not list `AED` or `SAR`. `Pricing::parseEuroRates()` derives them from the USD peg (`AED = USD * 3.6725`, `SAR = USD * 3.75`).
- **Sizing:** `AE` and `SA` use EU sizing for women's dresses (`DE/NL/SE/PL` scale: `EU-34 == AE/SA-34`), men's clothing (`FR/EU` scale), and women's/men's shoes (`groupEu`), with metric `cm` only.
- **FBA Offer & FNSKU Indexing on AE/SA (VERIFIED LIVE 2026-12-15):**
  - `fulfillment_availability` has `additionalProperties: false` — send `[{"fulfillment_channel_code": "AMAZON_EU"}]` **without** `marketplace_id`. Sending `marketplace_id` inside `fulfillment_availability` causes Amazon to drop `purchasable_offer` on most children (`AED 0.00 / Missing offer`).
  - With the clean payload (`AMAZON_EU` without `marketplace_id`), 24/24 verified `SWIMWEAR` & `ROBE` pilot SKUs across AE + SA automatically populated `fnSku` (`X002...`), `fulfillmentAvailability=['AMAZON_EU']`, and live AED/SAR `offers` within ~1–3 hours of direct `PUT`.
  - Direct `PUT` (`/listings/2021-08-01/items`) responds synchronously in <1s; `JSON_LISTINGS_FEED` on AE stayed `IN_PROGRESS` for hours — prefer direct `PUT`.
  - Verified across all 7 product types (`DRESS`, `SWIMWEAR`, `ROBE`, `APPAREL`, `SANDAL`, `BOOT`, `SHOES`): enforce single marketplace `language_tag` recursively (`en_AE` on AE, `ar_AE` on SA), convert US `as1` women's numeric sizes (`+32`) to `as4`, and deterministically auto-align `ERROR 8541` catalog-locked attributes (`item_name`, `shapewear_size`, `apparel_size`, `footwear_size`) during `VALIDATION_PREVIEW` / `PUT`.
- **Languages & A+ Content (VERIFIED LIVE 2026-12-17):** For **Listings Items SP-API**, use single-language `en_AE` on `AE` and `ar_AE` on `SA` (see `SP-API language_tag Rule` above; do not send `ar_SA` or mixed `en_AE`+`ar_AE`). For **A+ Content**, `AE` uses `en-AE` and `SA` (`A17E79C6D8DWNP`) ALSO uses **`ar-AE`** (NOT `ar-SA` — superseded: `POST /aplus/2020-11-01/contentDocuments` rejects `ar-SA` with HTTP 400 `Invalid contentLocale=ar_SA`, and all existing SA A+ docs use `ar-AE` / `en-AE`), with Arabic A+ headlines (`جدول المقاسات`, `ارتقِ بحضورك`, `الأسئلة الشائعة`) and `size_chart_sa`.
