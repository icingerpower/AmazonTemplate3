---
name: fill-shipment-packing
description: Fix missing FBA prep-category packaging errors ("Prep category is missing") on Amazon Seller Central Send to Amazon (confirm_content_step) workflow URLs using the user's logged-in Google Chrome via the persistent single-Allow CDP daemon.
---

# Fill FBA Shipment Packing / Prep Category (`fill-shipment-packing`)

This directory (`/home/cedric/Applications/AmazonTemplate3/ai-skills/fill-shipment-packing`) contains the automation skill, live DOM notes, and Playwright CDP driver for clearing `"Prep category is missing"` packaging errors on Amazon Seller Central **Send to Amazon** (`confirm_content_step?wf=...`) workflows.

## Prerequisites

1. The user's Google Chrome is running with remote debugging enabled (`chrome://inspect/#remote-debugging` → `/home/cedric/.config/google-chrome/DevToolsActivePort`) and logged in to Seller Central for the workflow's regional domain.
2. The persistent single-Allow CDP daemon (`/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py`) is running (`serve`), listening on `/tmp/create_page_chrome_daemon.sock`.
   - Check with:
     ```bash
     python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py ping
     ```
   - If not running, start it in the background (user clicks Chrome's native **Allow** prompt once):
     ```bash
     python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py serve 300000
     ```

## Components

1. **FBA Prep-Category Fix Driver** (`/home/cedric/Applications/AmazonTemplate3/ai-skills/fill-shipment-packing/fix_fba_prep.py`):
   - Attaches through `chrome_daemon.py` in a dedicated tab (`state["fba_packing_page"]`) — never closes user tabs and never calls `browser.close()`.
   - Calls `page.bring_to_front()` to avoid Chrome background-tab timer throttling (~5–10 s/SKU foreground vs 45+ s/SKU throttled).
   - Opens the given Send to Amazon URL (`https://sellercentral.amazon.<tld>/fba/sendtoamazon/confirm_content_step?wf=<WORKFLOW_ID>`), waits for Send to Amazon's two-phase load (catalog render → uploaded-file re-render → Stage B packing-template hydration) to settle, and clicks `"Show SKUs with errors"` (`kat-link[data-testid="file-upload-skus-in-error-filter-link"]` / `kat-checkbox[data-testid="filter-skus-in-error"]`).
   - For every visible SKU row with `kat-link[data-testid="sku-action-info-prep-missing-link"]` (`label="Prep category is missing"`):
     1. Clicks `"Prep category is missing"` to open `kat-modal[data-testid="modal-overlay"]` (`Prepare your FBA items`).
     2. Selects `"No prep needed"` (`value="NONE"`, or custom `--prep-category`) in `kat-dropdown[data-testid="prep-guidance-prep-category-dropdown"]`.
     3. Clicks **Save #1** (`kat-button[data-testid="prep-category-update-btn"]`).
     4. Waits for the modal to transition to `"Packing details"` (ignoring the spurious `kat-alert[data-testid="packing-template-danger-alert"]` `"Prep category for this SKU is missing. 1 Error"`).
     5. Clicks **Save #2** (`kat-button[data-testid="packing-template-save-button"]`) and waits until that Save button becomes `disabled` (and the danger alert clears).
     6. Clicks **Close** (`kat-button[data-testid="packing-template-cancel-button"]`) and verifies the prep-missing link count decrements.
   - Once all prep-missing SKUs on Page 1 are fixed, reloads the workflow URL and re-enables `"Show SKUs with errors"` so fixed SKUs drop off and the next batch of unfixed SKUs hydrates on Page 1, repeating until the error banner disappears (or only non-prep errors remain, which are reported in the final JSON summary).
   - Auto-recovers from transient UI/dropdown timeouts (up to 3 consecutive errors before aborting).
   - Does **not** click `"Confirm SKU"` (`skureadiness-confirm-update-button`), leaving final confirmation under the user's control.

## Usage

### 1. Dry-run / Inspect a Workflow URL

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/fill-shipment-packing/fix_fba_prep.py \
  "https://sellercentral.amazon.co.uk/fba/sendtoamazon/confirm_content_step?wf=<WORKFLOW_ID>" \
  --inspect
```

### 2. Pilot Run (Optional, First N SKUs)

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/fill-shipment-packing/fix_fba_prep.py \
  "https://sellercentral.amazon.co.uk/fba/sendtoamazon/confirm_content_step?wf=<WORKFLOW_ID>" \
  --max-skus 2
```

### 3. Fix All `"Prep category is missing"` SKUs Until None Remain

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/fill-shipment-packing/fix_fba_prep.py \
  "https://sellercentral.amazon.co.uk/fba/sendtoamazon/confirm_content_step?wf=<WORKFLOW_ID>"
```

### CLI Options

- `--inspect` / `--dry-run`: Open URL, apply error filter, and print JSON state without modifying any SKU.
- `--max-skus N`: Stop after fixing `N` SKUs (`0` = unlimited).
- `--prep-category CODE`: Prep category value (`NONE` default = `"No prep needed"`; also supports `ADULT`, `BABY`, `TEXTILE`, `FRAGILE`, `LIQUID`, `PERFORATED`, `GRANULAR`, `SMALL`).
- `--delay-ms MS`: Pacing pause between SKUs (default `200`).
- `--no-initial-reload`: Reuse the dedicated daemon tab if already on the exact workflow URL.

See [NOTES.md](file:///home/cedric/Applications/AmazonTemplate3/ai-skills/fill-shipment-packing/NOTES.md) for verified DOM selectors, Katal Shadow DOM rules, Send to Amazon's two-phase hydration timeline, and live validation logs.
