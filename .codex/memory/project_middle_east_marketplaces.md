---
name: project-middle-east-marketplaces
description: "Amazon Saudi Arabia (SA) and United Arab Emirates (AE) support — shared EU Merchant Token, isolated FBA pools, EU sizing, Arabic/English locales, and EU-only GSPR"
metadata:
  node_type: memory
  type: project
---

Amazon UAE (`AE`, `A2VIGQ35RCS4UG`, `Amazon.ae`, `AED`) and Amazon Saudi Arabia (`SA`, `A17E79C6D8DWNP`, `Amazon.sa`, `SAR`) are registered in `AmazonMarketplace` under `Region::MiddleEast` on the EU SP-API host (`sellingpartnerapi-eu.amazon.com` / `eu-west-1`).

- **Credentials & Reports:** Both `AE` and `SA` operate directly under the existing unified European Merchant Token (`AmazonApi/eu/sellerId` + `AmazonApi/eu/lwaRefreshToken`, via `AmazonMarketplace::lwaRegionKey() == "eu"`). Bulk orders/sales reports in `PaneStore` and `AmazonPricingRepository` group `Europe` + `Middle East` into one EU-account pass so they do not double-consume EU SP-API report quota.
- **Isolated FBA Pools:** `AmazonMarketplace::sharesMainlandEuFbaPool()` returns `false` for `AE`, `SA`, and `GB`. `AmazonInventoryApi` and `AmazonPricingRepository` keep `AE` and `SA` FBA inventory pools separate from the mainland EU pool (`"eu-mainland"`).
- **GSPR Strictly EU-Only:** `AmazonMarketplace::europeanUnion()` excludes `AE`, `SA`, and `GB`. Do not include `AE` or `SA` in `PaneGspr` or EU compliance workflows.
- **Exchange Rates:** ECB XML does not list `AED` or `SAR`. `Pricing::parseEuroRates()` derives them from the USD peg (`AED = USD * 3.6725`, `SAR = USD * 3.75`).
- **Sizing:** `AE` and `SA` use EU sizing for women's dresses (`DE/NL/SE/PL` scale: `EU-34 == AE/SA-34`), men's clothing (`FR/EU` scale), and women's/men's shoes (`groupEu`), with metric `cm` only.
- **Languages & Bilingual Listings:** `AE` defaults to English (`en_AE` / A+ `en-AE`) and `SA` defaults to Arabic (`ar_SA` / A+ `ar-SA`). Variation repair (`PaneSizing.cpp`) and Python uploaders preserve bilingual pairs (`en_AE`+`ar_AE`, `ar_SA`+`en_SA`) so neither language is deleted or overwritten. Arabic A+ headlines (`جدول المقاسات`, `ارتقِ بحضورك`, `الأسئلة الشائعة`) and `size_chart_sa` prevent A+ 403 language-mismatch rejections on `ar-SA`.
