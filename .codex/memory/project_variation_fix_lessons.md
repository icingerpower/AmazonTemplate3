---
name: variation-fix-lessons
description: "Hard-won SP-API rules for fixing broken parent/child variations (Broken child tab, JSON_LISTINGS_FEED)"
metadata:
  node_type: memory
  type: project
  originSessionId: 2717d467-073b-4960-a01c-ed13c3072bdf
---

Lessons from fixing broken Amazon EU variation families (July 2026, caftan family P-CAFTAN-CJYD2315867). The schema-driven feed in `PaneSizing::_buildFullVariationMessages` encodes these; keep them when refactoring.

**Why:** ~100 blind attempts failed because feeds returned ACCEPTED while async validation silently rejected or IGNORED the data. The fixes below came from reading real listing state (`checkListing`) + Product Type Definitions schemas.

**How to apply:**
- Attribute names are PER PRODUCT TYPE: APPAREL uses `size` (simple `{value, language_tag, marketplace_id}`, language_tag REQUIRED) + `color`; DRESS-like types use `apparel_size` composite + `color_name`/`color_map`. Sending the wrong set → feed warning 90000900 "attribute does not belong … ignoring" = accepted but never stored. Always read the listing's ACTUAL productType (`summaries[].productType`, differs per marketplace!) and its schema before choosing attributes.
- JSON_LISTINGS_FEED cannot delete attributes (op delete → "Invalid empty value"); the direct Listings Items PATCH can (`deleteListingAttribute`). Needed to purge legacy `apparel_size` junk that blocks validation forever (DE case).
- Composite size attribute is PER PRODUCT TYPE: clothing = `apparel_size`, SWIMWEAR = `shapewear_size` (same nested shape {size, size_system, size_class, body_type, height_type}). Canonical size value is `numeric_<n>`; `size_system` codes (as1/as3/as4/as6/as8) are REGIONAL (FR/ES=as4, DE=as3, IT=as6, MX=as1, IE=as8 for shapewear) — never borrow across regions. For shapewear the schema pins size_system to exactly ONE value per marketplace, so read it from `fetchCompositeSizeEnums` (no stored data needed).
- body_type/height_type=`regular` are OPPOSITE between the two composites: FORBIDDEN for apparel_size (error 90248 "not allowed") but REQUIRED for shapewear_size (error 99022 "does not have enough values"). Both conditional on [size_class, size_system, age_range_description.value]. Send them only for shapewear.
- `department` is language-tagged, not a variation dimension, not required — do NOT send it (a stale wrong-language stored value causes 100720; the wrong-language cleanup deletes size/color/department entries whose language_tag ≠ the marketplace's). `merchant_suggested_asin` must NOT be sent on parents (per-marketplace parent ASIN differs → 101077).
- Wrong collected child sizes: temporary per-SKU override map `kSizeOverrideFr` in `_buildFullVariationMessages` (SKU → FR-region size, converted to other regions).
- `age_range_description` must be the English enum ("Adult"), never localized display names ("Erwachsener") → error 100720. `canonicalAge` maps translations.
- BE (AMEN7PMS3EDWL) accepts ONLY language_tag `fr_BE` (schema $defs/language_tag enum).
- Amazon validation state lags: check issues ≥1h after a feed; the read-only "Check status" button (checkListing + schema props + stored attrs) is the ground truth and never resets propagation.
- Feed processing report + `/tmp/sp-api-feed-body-*.json` + `/tmp/sp-api-schema-*.json` dumps are the evidence trail.

Related: [[project_spapi_auth]]

## 2026-09-22 — Force repair for a selected child

- PaneSizing's **Fix selected row** invokes the existing parent + image workflow
  for just the selected child, including cells whose health checks pass. It can
  also submit the parent listing, as the existing variation repair requires.
  Inactive, unloaded and missing marketplace cells remain excluded, including
  marketplaces marked `(missing)` in the country list. Automatic fix buttons
  retain their previous targeting rules.
- Forced image repair excludes the target ASIN when choosing the same-color
  sibling source, so equal image counts do not cause a self-source skip. If no
  sibling has images, the existing workflow logs a skip. An image count does
  not establish that those images meet Amazon's requirements.
- `fetchChildHealth` checks catalog parent relationships and image variant
  counts, not seller listing suppression/issues. A `✓ 7` cell is therefore not
  proof that a listing is unsuppressed.
- The table reads the catalog's plain `size` attribute (preferring FR, then US,
  then DE). *(Superseded 2026-10-21: see below.)* The feed builder explicitly handles apparel/shapewear composites,
  but has no dedicated shoe-width handling. A displayed `43 EU` versus
  `43 EU Étroit` is not sufficient evidence to infer or overwrite width. Left
  unchanged: first compare affected and correct sibling catalog/listing size
  and width attributes, plus the actual product-type schema per marketplace;
  then consider a narrowly scoped shoe-specific repair with regression tests.
  The supplied Seller Central screenshot reports main-image suppression, not
  a width error. No live API reads or writes were needed for this code change.

## 2026-10-21 — Missing parent creation, `footwear_size` composite, and EU size priority (VERIFIED)

- **Missing / incomplete parent creation on a target marketplace (`P-CJNS1905163-BLACKRED` on `FR`):**
  - When a parent SKU does not exist on the target marketplace (`localAttrs` empty) or is an incomplete draft (`Missing information`, lacking `brand` or `item_name`), `_buildFullVariationMessages` must NOT leave `kLangTagged` attributes (`brand`, `item_name`, `product_description`, `bullet_point`) empty and must NOT copy another country's `recommended_browse_nodes` (e.g. `DE`'s node onto `FR`).
  - Instead, borrow `brand`, `item_name` (using the cleaned common prefix across children to strip per-child size suffixes), `product_description`, `bullet_point` (filtered to the target marketplace's `language_tag`), and the target marketplace's own `recommended_browse_nodes`, `country_of_origin`, and `condition_type` from the existing child listings on that same marketplace (`localBySku`).
  - Also submit the missing/incomplete parent synchronously via `AmazonCatalogApi::putListingProductOnly` (`PUT /listings/2021-08-01/items/{sellerId}/{sku}?requirements=LISTING_PRODUCT_ONLY`) before the async `JSON_LISTINGS_FEED`, and if Amazon returns `INVALID` with missing `attributeNames` in `issues`, auto-borrow those attributes from the local child listing and retry the `PUT`. Verified to create and link the missing parent on `FR`.
- **`footwear_size` composite handling:**
  - `SHOES` uses the `footwear_size` composite (`{size, size_system, size_class, age_group, gender, width, marketplace_id}`). Treating it as a simple `{value, language_tag}` attribute when missing on a child causes error `99022`. `_buildFullVariationMessages` now handles `footwear_size` as a composite attribute, preserving stored fields or borrowing regional sibling defaults (`refCompositeObj`) and applying user size overrides.
- **Catalog size extraction & EU priority:**
  - `extractCatalogSize` in `AmazonCatalogApi.cpp` falls back from flat `size` to composite `apparel_size` / `footwear_size` / `shapewear_size` (stripping `numeric_`).
  - `BrokenChildTable::populate` prioritizes `FR > ES/BE > DE/IT/NL/SE/PL > UK/IE > US/CA/JP` so EU sizes are never overwritten by US/UK sizes, and `FillerSize::convertSize` parses numeric tokens from suffixed strings like `"35 EU Schmal"` or `"4 Narrow"`.
  - Marketplaces where all children have `0` images (page not created) are excluded from broken-child warning highlights and `brokenMarketplaceCodes()`.

## 2026-12-15 — Inactive variation image collapse in Catalog Items API (VERIFIED)

- **Symptom:** On marketplaces where one color variation is active (`BUYABLE`, e.g. `CJNS3035718-BLACK-43` on DE/FR/IT/ES/NL/SE/PL) and another color is inactive/out-of-stock (`DISCOVERABLE` only, e.g. `CJNS3035718-BLUE-*`), `GET /catalog/2022-04-01/items/{asin}?includedData=images` returns the **active sibling's images** (Black) for the inactive child ASINs. On marketplaces where neither color is `BUYABLE` (UK/BE/IE/US/CA/MX), Catalog Items API returns the real Blue images.
- **Authoritative source:** `GET /listings/2021-08-01/items/{sellerId}?marketplaceIds=...&identifiers={asins}&identifiersType=ASIN&includedData=summaries,attributes` (`searchListingsItems`) returns the seller's own `main_product_image_locator` and `other_product_image_locator_1..8` (`media_location`) attributes — these retain the true per-variation full-resolution CDN URLs even on marketplaces where the variation is inactive and Catalog Items API collapses it.
- **Fix in `AmazonCatalogApi::fetchVariationFamily`:**
  - Step 3d batch-queries `searchListingsItems` by ASIN (20 per page, skipping refurbished `amzn*` SKUs and keeping the richest locator set per ASIN) and prefers those locators whenever Catalog images are empty, have a different main image ID, or have no more angles.
  - Falls back to distinct already-fetched UK Catalog images (`resolveCrossColorImageCollisions`) when Listings locators are absent (e.g. legacy listings or unconfigured `sellerId`) and two distinct colors share the same Catalog main image ID.
  - Step 4 parent-image fallback will not overwrite a child's single distinct image in a multi-color family with parent images from a different color.
  - `PaneSizing::_downloadVariantImages` self-heals previously poisoned folders by re-downloading cached files that are byte-identical across active colors when newly fetched URLs differ.
