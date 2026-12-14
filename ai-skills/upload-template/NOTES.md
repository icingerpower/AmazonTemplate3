# Upload Template Skill — Technical Notes & Live Findings

This document records verified Seller Central DOM selectors, URLs, workflow rules, and error-audit patterns discovered while developing the `upload-template` skill in `/home/cedric/Applications/AmazonTemplate3/ai-skills/upload-template`.

## 1. Persistent Chrome CDP Connection

- Reuse `/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py` (and `chrome_cdp.py`), which attaches once to the user's running Google Chrome (`chrome://inspect/#remote-debugging` -> `/home/cedric/.config/google-chrome/DevToolsActivePort`).
- User clicks Chrome's native **Allow** prompt **only once** for the entire multi-file upload session.
- Always work in dedicated tab(s) (`state["page"]`, `state["inv_page"]`) and **never** close the user's existing tabs or call `browser.close()`.

## 2. Template File Discovery & Marketplace Metadata

- Always upload `*FILLEDNEW*.xlsm` files (excluding `*-processing-summary.xlsm` and LibreOffice `.~lock.*` files).
- Every `FILLEDNEW` workbook embeds authoritative metadata in Row 1, Cell `A1` of its template sheet (starts with `settings=feedType=256&...`):
  - `primaryMarketplaceId`: e.g. `amzn1.mp.o.APJ6JRA9NG5V4` (strip `amzn1.mp.o.` prefix -> `APJ6JRA9NG5V4`).
  - `contentLanguageTag`: e.g. `it_IT`, `fr_FR`, `en_GB`, `fr_BE`, `nl_BE`, `ar_AE`, `en_AE`.
  - `labelRow=4`, `attributeRow=5`, `dataRow=7` (row 6 is the `ABC123` example row).
- Secondary-language templates share the same `primaryMarketplaceId` as their primary marketplace:
  - `en_FR` -> `A13V1IB3VIYZZH` (France, `en_GB` content)
  - `en_DE` -> `A1PA6795UKMFR9` (Germany, `en_GB` content)
  - `fr_BE` & `nl_BE` -> `AMEN7PMS3EDWL` (Belgium)
  - `en_CA` & `fr_CA` -> `A2EUQ1WTGCTBG2` (Canada)
  - `SA` (`ar_AE`) & `en_SA` (`en_AE`) -> `A17E79C6D8DWNP` (Saudi Arabia)

### Marketplace → Seller Central Domain & Account Switcher Label

Observed on `https://sellercentral.amazon.co.uk/account-switcher/default/merchantMarketplace` (account `Icinger Power`):

| Suffix(es) | Marketplace ID | Switcher Country Name | Seller Central Domain | Region |
|---|---|---|---|---|
| `FR`, `en_FR` | `A13V1IB3VIYZZH` | `France` | `sellercentral.amazon.co.uk` | EU |
| `DE`, `en_DE` | `A1PA6795UKMFR9` | `Germany` | `sellercentral.amazon.co.uk` | EU |
| `IT` | `APJ6JRA9NG5V4` | `Italy` | `sellercentral.amazon.co.uk` | EU |
| `ES` | `A1RKKUPIHCS9HS` | `Spain` | `sellercentral.amazon.co.uk` | EU |
| `UK` | `A1F83G8C2ARO7P` | `United Kingdom` | `sellercentral.amazon.co.uk` | EU |
| `NL` | `A1805IZSGTT6HS` | `Netherlands` | `sellercentral.amazon.co.uk` | EU |
| `SE` | `A2NODRKZP88ZB9` | `Sweden` | `sellercentral.amazon.co.uk` | EU |
| `PL` | `A1C3SOZRARQ6R3` | `Poland` | `sellercentral.amazon.co.uk` | EU |
| `fr_BE`, `nl_BE` | `AMEN7PMS3EDWL` | `Belgium` | `sellercentral.amazon.co.uk` | EU |
| `IE` | `A28R8C7NBKEWEA` | `Ireland` | `sellercentral.amazon.co.uk` | EU |
| `TR` | `A33AVAJ2PDY3EV` | `Turkey` | `sellercentral.amazon.co.uk` | EU |
| `COM` | `ATVPDKIKX0DER` | `United States` | `sellercentral.amazon.com` | NA |
| `en_CA`, `fr_CA` | `A2EUQ1WTGCTBG2` | `Canada` | `sellercentral.amazon.com` | NA |
| `MX` | `A1AM78C64UM0Y8` | `Mexico` | `sellercentral.amazon.com` | NA |
| `JP` | `A1VC38T7YXB528` | `Japan` | `sellercentral.amazon.co.jp` | JP |
| `AE` | `A2VIGQ35RCS4UG` | `United Arab Emirates` | `sellercentral.amazon.ae` | ME |
| `SA`, `en_SA` | `A17E79C6D8DWNP` | `Saudi Arabia` | `sellercentral.amazon.sa` | ME |

*(Note: verify cross-region switching behavior when switching from EU to NA/JP/AE/SA — Seller Central may either switch directly via `/account-switcher/default/merchantMarketplace` or require navigating to the target regional domain first and checking whether the Chrome session is logged in.)*

## 3. Verified Marketplace Switcher Flow (Same Pattern as `PaneGspr`)

- **Verify current marketplace:** `.dropdown-account-switcher-header-label-regional` inner text (e.g. `"France"`, `"Italy"`).
- **Switch marketplace:**
  1. Navigate to `https://{domain}/account-switcher/default/merchantMarketplace?returnTo=/listing/status`
  2. Wait for `page.get_by_text(countryName, exact=True).first` to be visible and click it.
  3. Click `page.get_by_role("button", name="Select Account").first` and wait for navigation.
  4. Verify `.dropdown-account-switcher-header-label-regional` equals `countryName` before uploading!
- **Important:** Changing marketplace in Seller Central affects all open tabs in that regional session (`"Store changed: Your marketplace selection has been changed. This will also affect any other tabs you have open."`). Never upload concurrently across two marketplaces in the same region.

## 4. Verified Spreadsheet Upload Flow

- **Upload page URL:** `https://{domain}/product-search/bulk` (also reachable via the `"Upload your spreadsheet"` button on `/listing/status`).
- **File input (inside Shadow DOM):** `kat-file-upload input[type="file"]` (shadow element `#kat-file-attachment`). Playwright's `set_input_files(path)` pierces the shadow root cleanly.
- **Wait for pre-upload completion:** For ~1.8 MB `.xlsm` files, Amazon uploads/pre-validates asynchronously (~4–10 s). Wait until:
  - `kat-file-item[file-status="complete"]` is present inside `kat-file-upload` shadow DOM, AND
  - `#submit-feed-button` no longer has the `disabled` attribute.
- **Submit:** Click `#submit-feed-button` (`Submit products`).
  - **Smaller files (≤~200 rows, live-verified Dec 11, 2026):** Seller Central shows `#open-upload-preview-btn` (`"Validate your file"`) instead of `#submit-feed-button`. Clicking it opens an AG-Grid preview modal with `#submit-button` (`"Submit"`); if preview validation flags any rows, clicking `#submit-button` opens `#submit-products-confirmation-submit-with-errors-btn` (`"Submit with errors"`). `sc_upload_driver.py` handles both flows automatically and records preview error columns.
  - **Known EU template pitfalls fixed Dec 11, 2026:**
    - `AMAZON_EU_RAFN` in `workingDirectory/amazonTemplate3/attributeEquivalent.csv` caused `AmazonTemplate3` to emit `AMAZON_EU_RAFN` (creating FBM offers instead of FBA) on EU marketplaces; removed `AMAZON_EU_RAFN` and added IT (`Logistica di Amazon (UE)`), PL (`Realizacja przez Amazon (Europa)`), and TR (`Amazon Lojistik (AB)`).
    - `FR` live validator rejects `Mince` for `footwear_size#1.width`; `FR` requires `Étroit` (`fr_BE` still accepts `Mince`).
- **Result:** Redirects automatically to `https://{domain}/listing/status?reference_id={BATCH_ID}&account_id=...`.
- **Rate limit (CRITICAL, live-verified Dec 10, 2026):** Amazon enforces a **limit of 5 spreadsheet uploads every 5 minutes per regional Seller Central account** (`kat-alert`: `"This file has a limit of 5 uploads every 5 minutes. Please try uploading this file later. THIS_ACCOUNT_UPLOADS_THROTTLED_WITH_MECHANICS..."`).
  - `sc_upload_driver.py` detects this alert immediately (no 60s timeout hang) and `batch_upload.py` backs off cleanly (75s per retry) — and interleaving regions (`EU` ↔ `NA` ↔ `JP`) lets one region cool down while another uploads!
  - Always recycle our dedicated working tab (`state["upload_page"]`) between uploads so Seller Central's SPA memory doesn't freeze.

## 5. Verified Status Polling & Processing Summary Download

- **Status page URL:** `https://{domain}/listing/status`
- **Row 1 selectors (`table tbody tr`):**
  - Filename & date: `td[data-cy-id="file-name-and-date:row-1"]`
  - Batch ID: `td[data-cy-id="feed-batch-id:row-1"]`
  - Counts (`successful / submitted`): `td[data-cy-id="feed-records-submitted-count:row-1"]` (`N/A` while in progress)
  - Status badge: `td[data-cy-id="status-indicator:row-1"] kat-badge` -> `label` attribute (`"In progress"`, `"Action required"`, `"Done"`, etc.)
  - Action dropdown (appears when finished): `td[data-cy-id="actions-container:row-1"] kat-dropdown-button.actions-dropdown`
    - Inside its shadow root: `button[part="dropdown-button-button-0"]` (`"Download Processing Summary"`), with `data-action='{"link":"/listing/api/partner/status/feeds/download?batchId=...&merchantId=...&frpRegion=..."}'`.
- **Save convention:** `<basename-without-ext>-processing-summary.xlsm` in the same template directory (matching existing FR/AE/SA summaries).
- **Timing:** A 1,875-SKU `.xlsm` takes several minutes (~8–15 min) to finish processing.

## 6. Processing Summary Analysis Notes

- Sheet index `1` (localized name: `Résumé du traitement des flux` in FR, `Feed Processing Summary` in EN, etc.) summarizes:
  - Total processed, successful, successful with other errors, failed, warnings.
  - Per-error-code summary table (`#`, `Code`, `Category`, `Store`, `Message`, `Field`, `Count`).
- Common expected/non-blocking codes on EU feeds (observed in FR):
  - `100632` (ERROR) / `100527` / `100528` (WARN): GPSR Responsible Person & Manufacturer info (handled via `PaneGspr` / Account Health).
  - `90000900` (WARN): Deprecated/ignored attributes (`supplier_declared_dg_regulation` / packaging / manufacturer contact in flat file).
- Real errors to flag immediately:
  - `18320`: Main image missing or invalid (suppression / white background / broken image).
  - `300404`: Image URL returned HTTP 404 (e.g. missing `-06.jpg` on `icinger.fr`).
  - `8007` / parent-child variation errors / duplicate color+size causing child exclusion.

## 7. Verified Manage Inventory Audit Rules & Live Italy Pilot Findings (`Batch 74561020797`)

- **URL:** `https://{domain}/myinventory/inventory?fulfilledBy=all&page={pg}&pageSize=25&sort=date_created_desc&status=all`
  - **Next-Gen UI redirect (Dec 10, 2026):** Seller Central may redirect `/myinventory/inventory` to `/amazonsell/manage-products?view=all&pageSize=25&pageIndex={pg-1}&orderBy=CREATE_DATE&isOrderAscending=false&ref=myi` (`orderBy=CREATE_DATE&isOrderAscending=false` sorts newest-first; `pageIndex` is 0-indexed!).
  - **Critical DOM gotcha on `/amazonsell/manage-products`:** Each SKU appears on multiple `[data-sku]` nodes: `<div class="product-cell-container" data-sku="...">` inside the desktop `<tr>` (with `Variations (N)` & `Parent ASIN`), a second mobile/compact `<div class="product-cell-container" data-sku="...">` without `Variations (N)`, and `<div class="ngs-dropdown" data-sku="...">` (`"Edit"`). Always target `div.product-cell-container[data-sku]`, read its `closest('tr')`, wait explicitly for `[data-sku]` before scraping (avoiding spinner misses), and never let a row with `varCount=None` overwrite an already-parsed row with `varCount != None`!
  - **Bilingual marketplace lesson (`CA`):** Submitting `en_CA` and `fr_CA` 20 seconds apart on Canada caused concurrent updates to `P-CJNS3544450-5CM-HEELS` that left 13 children detached (`39/52`); when a marketplace has 2 language templates, upload the primary language first and let it finish (or re-upload the primary template if a family detaches).
- **Critical DOM gotcha (`pageSize=25`):** Always use `pageSize=25`! Using `pageSize=50` or `pageSize=100` skips rows beyond row 25 because Seller Central virtualizes un-scrolled rows in the DOM while advancing pagination offsets by 50/100.
- **Verified DOM selectors:**
  - Row container: `[data-sku="<SKU>"]` (parent rows have `P-...` SKU and `Variations (N)` text + `Parent ASIN:`).
  - Variation expander chevron: `[data-sku="<PARENT_SKU>"] [class*="VariationExpander-module__expanderHeader"]`.
  - Product thumbnail: `img[alt="Product image"]` — check `src` contains `media-amazon.com/images/` (not `no-img` / `placeholder`). Do **not** rely on `naturalWidth > 0` because thumbnails have `loading="lazy"` until scrolled into view.
  - Inactive issue trigger: `Fix listing issue` link inside expanded child row (check 1 representative SKU per color, not every size).
- **Live Italy Pilot (`PUMPS-092-women-kitten-large-FILLEDNEW-IT.xlsm`, Batch `74561020797`):**
  1. **Upload & Ingestion:** Switched cleanly to `Italy` via `/account-switcher/default/merchantMarketplace` and uploaded via `/product-search/bulk`. All 45 parent families (1,875 rows) finished appearing in Manage Inventory in ~27 minutes (`All listings` grew from `9,495` → `11,302`).
  2. **Parents & Thumbnails:** `45 / 45` parents present, `0` missing parents, `0` broken parent thumbnails, and `0` broken child thumbnails across all 45 expanded families.
  3. **Variation Exclusion Caught Automatically:** `P-CJNS3544450-5CM-HEELS` (`B0HVK88QZR`) showed **`Variations (39)` instead of `52`**, with all 13 `CJNS3544450-CHAMPAGNE-5CM-33..45` SKUs orphaned outside the parent. Root cause caught pre-flight by `template_metadata.py`: both `GOLD` and `CHAMPAGNE` shared the exact same Italian `color[...]#1.value` (`"Champagne dorato"`). (Note: distinguish `color[...]#1.value` from `color[...]#1.standardized_values#1` — standardized color map can legitimately repeat, while `color#1.value` + `.size` must be unique per parent.)
  4. **Offer Status Anomaly (`Missing Offer`):** All newly created IT children showed `Missing Offer` (`Available (FBM)`) instead of `Inactive (FBA)` because the IT template set `fulfillment_availability#1.fulfillment_channel_code` to `AMAZON_EU_RAFN` instead of `Logistica di Amazon (UE)` (compare FR which used `Expédié par Amazon (UE)`).
  5. **Processing Summary Download & Timing:** Verified `expect_download()` on `kat-dropdown-button` → `button[part="dropdown-button-button-0"]` downloads `<stem>-processing-summary.xlsm` cleanly (~1.25–2.3 MB). For a 1,875-row feed, Seller Central takes **45+ minutes** after submission to finish compiling the `.xlsm` Processing Summary even after all rows are live in Manage Inventory — so batch uploads across all marketplaces must decouple **Submit** from **Download Summaries** and **Audit Inventory**.
  6. **Confirmed Error Codes in Downloaded IT (`74561020797`, `1,821 / 1,875`) and DE (`74558020797`, `1 / 1,875`) Summaries:**
     - **`8801` (13 SKUs, IT `ATTENZIONE` / DE `ACHTUNG`) — CRITICAL:** `CJNS3544450-CHAMPAGNE-5CM-33..45` excluded from `P-CJNS3544450-5CM-HEELS` because `CJNS3544450-GOLD-5CM-33..45` has identical `["size_name","color_name"]`! Root cause: FR had `"Champagne doré"` vs `"Doré champagne"`, which translated to the **exact same string** in 14 of 22 templates (`DE: Champagnergold`, `IT: Champagne dorato`, `EN: Champagne gold`, `NL/nl_BE: Champagnegoud`, `SE: Champagneguld`, `JP: シャンパンゴールド`).
     - **`300404` (3 missing `-06.jpg` URLs on `icinger.fr`, 43 SKUs):** `CJNS3314679-BLACK-10CM-35-06.jpg` (16 SKUs), `CJNS3314747-ROSE-RED-12CM-36-06.jpg` (15 SKUs), `CJNS2663958-Black-Suede-34-06.jpg` (12 SKUs).
     - **`101078` (11 SKUs):** External Product ID (GTIN) inconsistent across active Amazon websites.
     - **`100521` (DE only, 1,863 SKUs):** Standard 48-hour compliance review (`Wir überprüfen dieses Angebot... Es kann bis zu 48 Stunden dauern`).
  7. **Cross-Region Login Probe Verified (Dec 10, 2026):**
     - `sellercentral.amazon.co.uk` (EU), `sellercentral.amazon.com` (NA), `sellercentral.amazon.co.jp` (JP), and `sellercentral.amazon.ae` (AE) are all logged in and expose the exact same `.dropdown-account-switcher-header-label-regional` header and `/listing/status` table.
     - `sellercentral.amazon.sa` redirected to `/ap/signin` (note: SA may already be uploaded or require signing in on `.sa`).
     - Always navigate fresh (`page.goto`) before checking `.dropdown-account-switcher-header-label-regional` so a marketplace switch done in another Chrome tab never causes a stale header read.


