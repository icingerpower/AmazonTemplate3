---
name: mena-translate-listings
description: End-to-end SP-API extraction, bilingual Arabic (ar_AE) + English (en_AE) translation, schema validation (VALIDATION_PREVIEW), FBA-only publishing, and post-upload verification of existing Amazon EU/US product families onto Amazon UAE (amazon.ae) and Amazon Saudi Arabia (amazon.sa).
---

# Translate & Publish Existing Listings to Amazon.ae and Amazon.sa (`mena-translate-listings`)

This skill directory (`/home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings`) translates and publishes qualifying existing Amazon product families onto **Amazon UAE (`AE`, `A2VIGQ35RCS4UG`)** and **Amazon Saudi Arabia (`SA`, `A17E79C6D8DWNP`)** using **Full SP-API** (`Listings Items API` + `mode=VALIDATION_PREVIEW` + `JSON_LISTINGS_FEED`), storing all per-product artifacts under `/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/`.

## Business Rules (Confirmed)

1. **Fulfillment channel:** Always **FBA only** (`fulfillment_channel_code = "AMAZON_EU"`). Never create FBM (`DEFAULT`) offers here.
2. **Marketplace language rules (VERIFIED LIVE 2026-12-14 against zero-error AE & SA listings):**
   - **Amazon UAE (`AE`, `A2VIGQ35RCS4UG`)**: ALL language-tagged attributes MUST be **`en_AE` only**.
   - **Amazon Saudi Arabia (`SA`, `A17E79C6D8DWNP`)**: ALL language-tagged attributes MUST be **`ar_AE` only** (Arabic title, bullets, description, keywords, color; never `ar_SA`). Amazon SA automatically generates the `en_AE` English storefront view from the `ar_AE` listing.
   - **NEVER** mix `en_AE` and `ar_AE` on the same SKU (neither in one `PUT` nor via a follow-up `PATCH`) — Amazon's async validator flags mixed-language SKUs with `ERROR 100720` (`ATTRIBUTE_SUPPRESSED`).
3. **Eligibility filter (evaluated at true live parent-family level):**
   - **Burkini & Muslim Women Dresses:** `>= 3` sales in the last 12 months.
   - **Muslim Men Dresses & Heels/Shoes/Boots:** `(created < 2 years ago) OR (sales in last 3 years > 0)`.
   - **3-year sales history:** Amazon SP-API `Orders` / `Sales` APIs retain 24 months max; `build_manifest.py` merges SP-API 12m/24m sales with local Seller Central order CSV/TSV files (`--orders-csv`) to cover months 25–36.
4. **Separate AE & SA Seller Accounts:**
   - EU: Seller ID `A4ULFPTF5ZHJH`
   - AE (`A2VIGQ35RCS4UG`): Seller ID `A2M9G5XGXEXSYW` → keyring `AmazonApi/ae/lwaRefreshToken` + `settings.ini` `ae\sellerid`
   - SA (`A17E79C6D8DWNP`): Seller ID `AUCP1LWI9M3D1` → keyring `AmazonApi/sa/lwaRefreshToken` + `settings.ini` `sa\sellerid`
   - All three share host `sellingpartnerapi-eu.amazon.com`, but each requires its own LWA refresh token.
5. **Sizing, Pricing & Content Guardrails:**
   - **Sizing:** Match target schema `size_system` (`as4` = FR/ES/BE numeric `36..46` on AE/SA `DRESS` with `body_type=regular` & `height_type=regular`, EU `33..46` for footwear; `cm` only, no inches in Arabic).
   - **Brand Registry prerequisite:** Both `A2M9G5XGXEXSYW` (AE) and `AUCP1LWI9M3D1` (SA) must be linked as authorized selling accounts for `Musuly` and `Pradize` in Amazon Brand Registry before uploading (otherwise SP-API returns `5461` / `5995`).
   - **Pricing:** Converted from live EUR base price via USD-pegged rates (`AED = EUR * 3.9920`, `SAR = EUR * 4.0763`, rounded to `.99`; `list_price` = `our_price * 1.30`, rounded to `.99`).
   - **ASIN matching:** Children include live `externally_assigned_product_identifier` (EAN/GTIN) + `merchant_suggested_asin` (NEVER send `merchant_suggested_asin` on parents) so reviews carry over.
   - **Linting & MENA sanitizer:** No em-dashes (`—`) or en-dashes (`–`), title ≤ 200 chars, 5 bullets, description ≤ 2,000 chars, `generic_keyword` ≤ 249 **UTF-8 bytes** (Arabic chars are 2 bytes each!), and sensitive terms (`stripper`, `pole dance`, `sexy`, `fetish`, `erotic`) are sanitized to neutral fashion copy.

## Directory Layout

- `mena_auth.py` — Securely store & verify per-account `AE` and `SA` LWA refresh tokens in `org.freedesktop.secrets` + `settings.ini` (never logs secrets).
- `extract_family.py` — Live multi-marketplace EU/UK/US SP-API extractor (resolves true parent + all child SKUs, merges richest `FR` bullets, `DE` EU dress sizes & EUR prices, `UK`/`US` English baseline, GTINs, ASINs, and `m.media-amazon.com` CDN images).
- `translate_mena.py` — Bilingual `en_AE` + `ar_AE` AI translator with disk cache, strict UTF-8/Arabic/length linter, MENA copy sanitizer, and human-readable `preview_translations.md`.
- `build_mena_payload.py` — Schema-driven compiler against live AE/SA Product Type Definitions JSON Schema (`apparel_size`/`shapewear_size`/`footwear_size`, `recommended_browse_nodes`, FBA `AMAZON_EU`, AED/SAR pricing, atomic `ar_AE`+`en_AE`).
- `upload_and_verify.py` — `--preview` (`mode=VALIDATION_PREVIEW`, zero writes), `--upload` (direct `PUT` with closed-loop repair for pilots), `--feed` (`JSON_LISTINGS_FEED` batching for large waves), and `--verify` (`checkListing` 1h+ post-upload audit), all journaled in crash-safe JSONL.
- `build_manifest.py` — Computes target manifest applying the `<2y OR 3y sales` + `>=3` 12m rules with local CSV order merging.
- `browse_nodes.json` — Verified `AE` & `SA` browse node IDs per product type/subcategory.

## Standard Workflow (Pilot & Production)

### 0. Store & Verify AE / SA LWA Refresh Tokens (One-Time)
```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/mena_auth.py \
  store-token --region AE --seller-id A2M9G5XGXEXSYW
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/mena_auth.py \
  store-token --region SA --seller-id AUCP1LWI9M3D1
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/mena_auth.py check
```

### 1. Extract Live Family From EU/UK/US SP-API
```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/extract_family.py \
  --sku CJLY150038803CX \
  --out-dir /home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/mena-01-P-DJELLA-CJLY1285374
```

### 2. Generate & Lint Bilingual (`en_AE` + `ar_AE`) Copy
```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/translate_mena.py \
  --family-dir /home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/mena-01-P-DJELLA-CJLY1285374
```
Review `preview_translations.md` in the family folder before uploading.

### 3. Compile Schema-Driven Payloads & Run Zero-Write `VALIDATION_PREVIEW`
```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/build_mena_payload.py \
  --family-dir /home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/mena-01-P-DJELLA-CJLY1285374 \
  --markets AE,SA

python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/upload_and_verify.py \
  --family-dir /home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/mena-01-P-DJELLA-CJLY1285374 \
  --markets AE,SA --preview
```

### 4. Upload & Verify (≥1h After Upload)
```bash
# Single-family pilot (direct PUT with closed-loop repair):
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/upload_and_verify.py \
  --family-dir /home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/mena-01-P-DJELLA-CJLY1285374 \
  --markets AE,SA --upload

# Verify propagation, parent/child linkage, FNSKU, FBA (`AMAZON_EU`), and live AED/SAR price (1–3h later):
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/upload_and_verify.py \
  --family-dir /home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/mena-01-P-DJELLA-CJLY1285374 \
  --markets AE,SA --verify

# Crash-safe resumable batch publishing (prioritizes bestsellers, skips existing/done & cross-model sibling SKUs):
python3 -u /home/cedric/Applications/AmazonTemplate3/ai-skills/mena-translate-listings/run_batch.py \
  --limit 20 --markets AE,SA --max-consecutive-failures 4 --pace-seconds 1.5
```

### Live-Verified SP-API Gotchas (2026-12-14 / 2026-12-15)
- **FREE AI CLI backend by default (`--backend cli`, `--cli auto`):** `translate_mena.py` and `upload_and_verify.py` default to the free local AI CLIs (`agy --print` -> `codex exec` -> `claude -p`). Never call the paid OpenAI API unless explicitly requested (`--backend openai`).
- **Single consistent language per marketplace:** `AE` = `en_AE` ONLY, `SA` = `ar_AE` ONLY (never mix `en_AE` and `ar_AE` on the same SKU — triggers `ERROR 100720`; `_enforce_single_language_tag()` enforces this recursively).
- **FBA (`fulfillment_availability`):** Always send `[{"fulfillment_channel_code": "AMAZON_EU"}]` **without** `marketplace_id` (`additionalProperties: false`). Including `marketplace_id` causes Amazon to drop `purchasable_offer` (`AED 0.00 / Missing offer`). With the clean payload, `fnSku`, `AMAZON_EU`, and live AED/SAR prices populate automatically within ~1–3 hours.
- **US-only children (`as1` -> `as4`):** `build_mena_payload.py` converts US `as1` women's numeric sizes (`2..24`) to AE/SA `as4` (`+32`, e.g. `numeric_6` -> `numeric_38`) and inherits the sibling median EUR price if any child lacks an EU price.
- **Catalog-locked attributes (`ERROR 8541`):** `upload_and_verify.py --preview` and `--upload` deterministically auto-align catalog-locked `item_name`, `shapewear_size`, `apparel_size`, `footwear_size`, etc. to Amazon's expected value and persist the repaired payload.
- **Direct `PUT` vs `JSON_LISTINGS_FEED`:** Prefer direct `PUT` (`--upload`) on AE/SA; `JSON_LISTINGS_FEED` can remain `IN_PROGRESS` for hours on AE.
