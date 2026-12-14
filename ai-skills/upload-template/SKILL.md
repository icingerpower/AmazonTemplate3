---
name: upload-template
description: Upload Amazon Seller Central *FILLEDNEW*.xlsm templates across marketplaces using the user's logged-in Google Chrome via a persistent single-Allow CDP daemon, download and analyze Processing Summaries, and audit Manage Inventory (missing products, variation grouping / duplicate color+size exclusions, valid thumbnails, and per-color Inactive vs GPSR/white-background checks).
---

# Upload Amazon Seller Central Templates (`upload-template`)

This directory (`/home/cedric/Applications/AmazonTemplate3/ai-skills/upload-template`) contains the automation skill, live DOM notes, and scripts for uploading `*FILLEDNEW*.xlsm` spreadsheets to Amazon Seller Central across EU, NA, JP, and ME marketplaces, downloading Processing Summaries, and auditing Manage Inventory.

## Components

1. **Persistent Chrome CDP Daemon** (`/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py`):
   - Attaches once to the user's running Chrome (`chrome://inspect/#remote-debugging` → `/home/cedric/.config/google-chrome/DevToolsActivePort`) so Chrome only prompts **Allow** once for the entire session.
   - Always works in dedicated tabs (`state["upload_page"]`, `state["inv_page"]`) and never closes user tabs or calls `browser.close()`.
2. **Template Metadata & Pre-Flight Checker** (`template_metadata.py`):
   - Discovers `*FILLEDNEW*.xlsm` files (excluding `*-processing-summary.xlsm` and lock files).
   - Reads authoritative `primaryMarketplaceId`, `contentLanguageTag`, `attributeRow`, and `dataRow` from Row 1 Cell `A1` (`settings=...`).
   - Maps every marketplace ID to its Seller Central regional domain (`sellercentral.amazon.co.uk`, `.com`, `.co.jp`, `.ae`, `.sa`) and exact `/account-switcher/default/merchantMarketplace` country name.
   - Pre-flight detects duplicate `(color[...]#1.value, .size)` collisions within each parent family before upload (the exact cause of child SKUs being excluded from variation families).
3. **Processing Summary Parser** (`processing_summary_parser.py`):
   - Parses downloaded `*-processing-summary.xlsm` sheet index `1` (`Feed Processing Summary` / localized equivalents).
   - Categorizes issues into `expected_gpsr` (`100632`, `100527`, `100528`), `expected_ignored_attr` (`90000900`), `image_errors` (`18320`, `300404`, `20000`–`20009`), `variation_errors` (`8007`, `8016`, `8801`–`8805`), `other_errors`, and `other_warnings`.
4. **Seller Central Driver** (`sc_upload_driver.py`):
   - `preflight <file.xlsm>`: Inspect marketplace target, family/child counts, and duplicate `(color, size)` collisions.
   - `upload <file.xlsm> [--state-file upload_state.json]`: Switch Seller Central marketplace (verified via `.dropdown-account-switcher-header-label-regional`), navigate to `/product-search/bulk`, attach file to `kat-file-upload input[type='file']`, wait for `kat-file-item[file-status='complete']` + enabled `#submit-feed-button`, submit, and capture `batch_id`.
   - `status <file.xlsm> [--batch-id ID]`: Check `/listing/status` status badge and processed counts.
   - `download <file.xlsm> [--batch-id ID]`: Click `kat-dropdown-button` → `button[part='dropdown-button-button-0']` (`Download Processing Summary`), save as `<stem>-processing-summary.xlsm`, and parse error buckets.
   - `audit <file.xlsm> [--expand-children] [--check-inactive]`: Scan Manage Inventory sorted by `Date Created: New to old` with **`pageSize=25`** (larger page sizes skip virtualized rows) to verify:
     - Zero missing parents and exact `Variations (N)` child counts (flags excluded/orphaned children).
     - Valid Amazon CDN product thumbnails (`m.media-amazon.com/images/...`) on parents and expanded children.
     - One `Fix listing issue` check per color on `Inactive` children to confirm violations are only GPSR (Responsible Person / Manufacturer / Warning & safety) and not white-background / image-quality suppressions.

5. **Multi-Marketplace Batch Orchestrator & Mistake Diagnostic Planner** (`batch_upload.py`, `fix_color_collisions.py`):
   - `batch_upload.py preflight <folder>`: Discovers all `*FILLEDNEW*.xlsm` files, probes Chrome login sessions across EU/NA/JP/ME, flags duplicate `(color, size)` collisions (exact `8801` predictor), and shows which files already have processing summaries.
   - `batch_upload.py diagnose <folder>`: Cross-analyzes all `*FILLEDNEW*.xlsm` templates, downloaded `*-processing-summary.xlsm` files, and `inventory_audit.json` to catch catalog/variation/image mistakes (`8801` variation exclusions, `18320` main image rejections, `300404` broken image URLs, `101078` GTIN inconsistencies, `100521` 48h compliance reviews) and generates an actionable **`<folder>/remediation_plan.md`** with exact proposed fixes in both `.xlsm` workbooks and local AI buffer `.ini` files.
   - `fix_color_collisions.py <folder> [--apply] [--backup-dir DIR]`: Dry-runs or surgically fixes duplicate `(color#1.value, size)` collisions by updating only `xl/sharedStrings.xml` and the exact colliding `color#1.value` cells in each `.xlsm` zip (leaving all other XML, Row 1 `settings=`, drawings, and styles byte-for-byte untouched) **and** patching the matching canonical keys in `filledTexts.ini` so future `AmazonTemplate3` runs do not re-introduce the collision.
   - `batch_upload.py submit <folder> [--only ...] [--skip ...] [--allow-duplicates]`: Uploads pending templates grouped by region (`EU → NA → JP → ME`), skipping already-submitted or already-summarized files and blocking templates with duplicate `(color, size)` unless `--allow-duplicates` is passed. Saves crash-safe state to `<folder>/upload_state.json`.
   - `batch_upload.py download <folder>`: Downloads completed `*-processing-summary.xlsm` files, parses error buckets, and writes `<folder>/upload_report.md`.
   - `batch_upload.py audit <folder> [--expand-children] [--check-inactive]`: Audits Manage Inventory across marketplaces and saves `<folder>/inventory_audit.json`.

## Operational Workflow (Decoupled for Large Files)

Large ~1,900-row spreadsheets take ~25–30 min to ingest all SKUs and 45+ min for Seller Central to finalize the downloadable `.xlsm` Processing Summary. For batch runs across many marketplaces:
1. Run `batch_upload.py preflight <folder>` and `batch_upload.py diagnose <folder>` first. If any mistakes are detected (such as duplicate `(color, size)` collisions), review `<folder>/remediation_plan.md` and propose the fix plan to the user (or apply `fix_color_collisions.py --apply` when authorized).
2. Run `batch_upload.py submit <folder>` sequentially per marketplace (recording `batch_id`s in `upload_state.json`).
3. Run `batch_upload.py download <folder>` once batches transition from `In progress` to `Action required` / `Done`.
4. Run `batch_upload.py audit <folder> --expand-children --check-inactive` and re-run `batch_upload.py diagnose <folder>` to verify Manage Inventory state and produce a post-upload remediation plan if any new issues appeared.

See [NOTES.md](file:///home/cedric/Applications/AmazonTemplate3/ai-skills/upload-template/NOTES.md) for detailed DOM selectors and live Italy pilot findings.
