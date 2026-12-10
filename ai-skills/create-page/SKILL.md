---
name: create-page
description: End-to-end creation of a new Amazon product family from scratch across FR and all 14 other Amazon marketplaces (1688 scrape, GS1 France bulk GTIN creation, 6-image luxury photoshoot, icinger.fr FTPS hosting, GPSR manufacturer update, headless AmazonTemplate3 filling, and SP-API closed-loop upload/fix).
---

# Create Amazon Product Page From Scratch (`create-page`)

This directory (`/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page`) contains the end-to-end automation skill and scripts to create a brand-new product page across **Amazon FR first**, and then across **all other configured Amazon marketplaces** (`DE, ES, IT, NL, SE, PL, BE, IE, TR, UK, US, CA, MX, JP`).

## Architecture Overview

1. **Chrome CDP Attachment (`chrome_cdp.py`, `chrome_daemon.py`)**:
   - `chrome_daemon.py` holds **one persistent** Playwright CDP connection to the user's running Google Chrome over a private `0600` Unix socket so Chrome only prompts **Allow** once for the entire browser workflow, never closes open tabs, and never touches cookie files.
   - Immediately stops with exit code `42` if any CAPTCHA or login gate appears so the user can complete it directly in Chrome.

2. **1688 Offer & Supplier Contact Scraper (`scrape_1688_single.py`, `inspect_1688_truth_cdp.py`)**:
   - Extracts `offerTitle`, `skuProps`, `skuInfoMap` (stock + CNY prices), `productAttributes`, `packInfo`, lazy-loaded `商品详情` / `商品评价` truth photos, and `page/contactinfo.htm` manufacturer details so image generation never invents garment details.

3. **GS1 France CodeOnline GTIN Manager (`gs1_gtin_manager.py`, `run_gs1_and_supplier_cdp.py`)**:
   - `prepare`: Builds `Modele_import_GS1__FranceFILLED.xlsx` preserving the blank template's 10,000-row structure, string GPC category code (e.g. `'10001333'` for Dresses), `Pradize`, `1 PIECE`, and populated Column N (`SKU`).
   - Bulk creation flow on `https://codeonline-gtin.gs1.fr/dashboard/list`: click **`Nouveau`** → **`Créer plusieurs GTIN`** (`/dashboard/import/template/2`) → *Des produits neufs de vos propres marques* → *J'ai compris* → *Tous produits* → *Suivant* → upload → *Importer* → *Confirmer* → *Exporter les GTIN* → writes `gtins.json` (`ean13` + `gtin14`). (Never use top-bar `"Importer"`, which goes to `/import/template/1` for pre-existing GTINs.)

4. **6-Image Flat Photoshoot & Hosting (`finalize_photoshoot_qc.py`, `upload_images_imgbb.py`)**:
   - Outputs all 6 `.jpg` files per color flat in `/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-photoshots-full-ai/<folder>/` (European model: `MAIN` knee-cropped 45° front-side on `#FFFFFF` with `8px` borders, `-02` straight front, `-03` straight rear facing away, `-04` waist-up portrait, `-05` modern lifestyle room, `-06` macro fabric/lace zoom).
   - **Important**: Host final Amazon listing images on **`icinger.fr`** (`https://icinger.fr/cedricteam/images/<folder>/` via `ImageHost` FTPS credentials in keychain/settings.ini); Amazon's image crawler times out on `i.ibb.co` (`ASYNC ERROR 20000`).

5. **GPSR Manufacturer Updater (`update_clothes_supplier.py`, `apply_cj_spu.py`)**:
   - Appends the CJ SPU, `120x120` embedded thumbnail, English manufacturer contact string, and 1688 contact URL to `/home/cedric/Dropbox/freelancers/projects/amazon/product-GPSR/manufacturer/suppliers-pradize-clothes.xlsx` (resolving column headers dynamically).

6. **Headless C++ Template Engine (`template-cli`)**:
   - Built at `/home/cedric/Applications/AmazonTemplate3/build-release/AmazonTemplate3/template-cli`.
   - Step 2 (FR first, `--only-from fill`) and Step 3 (all V02 targets: `DE,ES,IT,NL,SE,PL,TR,UK,IE` and `COM,en_CA,MX`). Always include normalized `#1` mandatory overrides (e.g. `inner#1.material#1.value`, `apparel_size#1.*`, `department#1.value`, `color#1.*`, `closure#1.type#1.value`) and back up `mandatoryFieldIds.ini` before runs.

7. **SP-API Upload & Closed-Loop Error/Fix Engine (`spapi_template_uploader.py`, `publish_be_and_jp.py`)**:
   - Converts `FILLEDNEW-<LOCALE>.xlsm` rows into SP-API `Listings Items API` payloads using Row 1 `attributeSettings` + Amazon's live Product Type Definition JSON Schema.
   - Uploads Parent (`LISTING_PRODUCT_ONLY`) then Children (`LISTING`), reads synchronous & asynchronous `issues`, auto-repairs validation errors, and verifies live ASINs, variation relationships, and Amazon CDN image ingestion.
   - `publish_be_and_jp.py` handles `BE` (`AMEN7PMS3EDWL`, `fr_BE`) directly from the verified FR payload and `JP` (`A1VC38T7YXB528`, `ja_JP`) with probed live JP seller ID, `numeric_go` (`go_7`–`go_13`) sizing, and integer JPY pricing.
