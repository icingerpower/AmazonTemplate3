# Fill FBA Shipment Packing Skill — Technical Notes & Live Findings

This document records verified Amazon Seller Central **Send to Amazon** (`confirm_content_step`) DOM selectors, Katal Shadow DOM behaviors, SPA hydration gotchas, and live run observations captured while building `/home/cedric/Applications/AmazonTemplate3/ai-skills/fill-shipment-packing`.

---

## 1. Persistent Chrome CDP Connection & Foreground Throttling

- Reuses `/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py` over `/tmp/create_page_chrome_daemon.sock`.
- Uses dedicated tab `state["fba_packing_page"]`. Never closes user tabs and never calls `browser.close()`.
- **CRITICAL (`page.bring_to_front()`):** Chrome heavily throttles background tabs. Without calling `page.bring_to_front()`, Playwright `wait_for_function` polling and Seller Central timers slow a single SKU cycle from **~5–10 s** down to **45–90+ s**. Always bring the working tab to the front before navigating or looping.

---

## 2. Send to Amazon (`confirm_content_step`) Verified DOM Selectors

Tested live on `https://sellercentral.amazon.co.uk/fba/sendtoamazon/confirm_content_step?wf=wfa3480267-dc72-4418-9078-17beed825f10` (marketplace `France`, EU account `Icinger Power`, 54 error SKUs across 370 ready / uploaded SKUs).

### Error Banner & Filter Controls

- **Error banner:** `kat-alert[data-testid="file-upload-skus-in-error-banner"]`
  - Text format: `"(54) SKUs from the uploaded file have errors."`
  - Decrements live immediately after each SKU is saved & closed (`54 → 53 → ... → 1 → absent`).
  - Completely disappears from the DOM when `0` SKUs have errors.
- **"Show SKUs with errors" banner link:** `kat-link[data-testid="file-upload-skus-in-error-filter-link"]` (`label="Show SKUs with errors"`).
- **"Only show SKUs with errors" checkbox:** `kat-checkbox[data-testid="filter-skus-in-error"]` (`label="Only show SKUs with errors"`).
  - Read state via JS property `Boolean(el.checked)` (light-DOM `innerText` is empty because Katal renders the label in Shadow DOM).

### SKU Table Rows & Action Column

- **Row container:** `[data-testid="sku-row-information-details"]` (25 rows per page by default; `kat-dropdown[data-testid="page-size-dropdown"]` = `"25"`).
- **SKU text:** `[data-testid="msku"]` (`"SKU:\u00a0<SKU>"`), regex `/SKU:\s*([^\n]+)/`.
- **Packing details column:** `[data-testid="sku-row-col-packing-template"]` → `[data-testid="packing-template"]` → `[data-testid="manifest-file-upload-packing-detail"]` (`"Individual units"`).
- **Information/action column:** `[data-testid="sku-row-col-action-info"]` → `[data-testid="sku-action-info"]`.
- **"Prep category is missing" link:** `kat-link[data-testid="sku-action-info-prep-missing-link"]` (`label="Prep category is missing"`).
  - **CRITICAL Katal gotcha:** `kat-link` renders its text inside Shadow DOM, so light-DOM `row.innerText` does **NOT** contain `"Prep category is missing"`! Always query by `[data-testid="sku-action-info-prep-missing-link"]` (or inspect its `label` attribute), never by regex on `row.innerText`.
- **Row state after fix:**
  - `sku-action-info-prep-missing-link` disappears; row action text updates to `"Prep not required\nUnit labelling: By seller - Print SKU labels\nMore inputs"`.
  - `kat-input[data-testid="sku-readiness-number-of-units-input"]` and `kat-button[data-testid="skureadiness-confirm-update-button"]` (`label="Confirm SKU"`) transition from `disabled="true"` to enabled.
  - The fixed row stays visible in-place on the current page until the error filter is refreshed / page is reloaded.

### Pagination Gotchas

- `kat-pagination[data-testid="sku-paging"]` exists in the DOM with `0×0` dimensions (hidden/unused).
- The active visible paginator is `div[data-testid="sku-old-paging"]`:
  ```html
  <div class="paging flex-row" data-testid="sku-old-paging">
    <div><a href="javascript:void(0);">&lt;&lt;&nbsp;First</a></div>
    <div><a href="javascript:void(0);">&lt;&nbsp;Previous</a></div>
    <div>Page 1</div>
    <div><a href="javascript:void(0);">Next&nbsp;&gt;</a></div>
  </div>
  ```
- **Regex gotcha:** `sku-old-paging.innerText` concatenates children without spaces (`"<< First< PreviousPage 1Next >"`), so `/Page 1\b/` fails! Always inspect child `div` text individually (`/^Page\s+\d+$/i`).
- **Preferred batch strategy:** Rather than clicking `Next >` after clearing Page 1, reload the workflow URL and re-enable `"Show SKUs with errors"` so all fixed SKUs drop out and the next 25 unfixed SKUs slide onto Page 1 cleanly.

---

## 3. Exact Modal State Machine (Two-Save Quirk)

Clicking `kat-link[data-testid="sku-action-info-prep-missing-link"]` opens a two-stage modal inside `kat-modal[data-testid="modal-overlay"][visible="true"]`:

### Stage 1 — `"Prepare your FBA items"` (`data-testid="prep-labeling-header"`)

- **SKU verification:** `[data-testid="msku"]` inside modal.
- **Prep category dropdown:** `kat-dropdown[data-testid="prep-guidance-prep-category-dropdown"]` (`name="prepCategoryDropdown"`, initial `value="UNKNOWN"`).
  - Verified options (`options` attribute / `[role="option"]` `kat-option` inside shadow root):
    - `ADULT` → `"Adult"`
    - `BABY` → `"Baby products"`
    - `TEXTILE` → `"Clothing, fabric, plush and textiles"`
    - `FRAGILE` → `"Fragile/glass"`
    - `LIQUID` → `"Liquids (non glass)"`
    - `PERFORATED` → `"Perforated packaging"`
    - `GRANULAR` → `"Powder, pellets and granular"`
    - `SMALL` → `"Small"`
    - `NONE` → `"No prep needed"`
  - **Dropdown timing note:** After clicking `kat-dropdown`, explicitly `wait_for(state="visible")` on `[role="option"]` before clicking `"No prep needed"`, then wait until `dd.value === "NONE"` AND Save #1 is enabled.
- **Save #1 button:** `kat-button[data-testid="prep-category-update-btn"]` (`label="Save"`, starts `disabled="true"`, becomes enabled once prep category is selected).
- **Cancel button:** `kat-button[data-testid="prep-modal-cancel-btn"]` (`label="Cancel"`).

### Stage 2 — `"Packing details"` (After Clicking Save #1)

- Clicking Save #1 does **not** close the modal; it transitions in-place to `"Packing details"`.
- **Spurious danger alert (EXPECTED — IGNORE):**
  - `kat-alert[data-testid="packing-template-danger-alert"]` (`variant="danger"`):
    `"Prep category for this SKU is missing. Choose the prep category that applies to this SKU, and complete any required prep and labelling for each sellable unit. 1 Error"`
  - Observed on **100% of fixed SKUs** (54/54). Ignore this stale alert and click Save #2 directly.
- **Save #2 button:** `kat-button[data-testid="packing-template-save-button"]` (`label="Save"`, `variant="primary"`, initially **enabled**).
  - Clicking Save #2 persists the prep category, clears `packing-template-danger-alert`, and sets `packing-template-save-button` to **`disabled=true`** (deterministic completion signal — takes ~3–4 s).
- **Close button:** `kat-button[data-testid="packing-template-cancel-button"]` (`label="Close"`, `variant="secondary"`).
  - Modal stays open after Save #2 finishes; click Close and wait for `kat-modal[data-testid="modal-overlay"]` to disappear (`!m || m.getAttribute('visible') === 'false'`).

---

## 4. Critical Send to Amazon SPA Hydration Gotchas (Live-Timed)

Profiling `page.goto(confirm_content_step?wf=...)` every 1.5 s revealed **two separate asynchronous hydration traps** that cause naive scripts to falsely conclude "0 errors remaining" or "non-prep error":

### Trap A — Two-Phase Initial Page Load (~11.6 s)

| Time after `goto` | DOM State | Why Naive Waits Fail |
|---|---|---|
| `~1.2 s` | `rows=0`, `tabs=[]`, `banner=None` | SPA shell still mounting |
| `~4.7 s` | `rows=25`, `nonEmptyT=25`, `banner=None`, `r0='084-CRYOGEX-EYES'` | **Unfiltered catalog momentarily renders before the uploaded-file workflow applies!** A naive `rows.length > 0` wait exits here and thinks `banner=None` means 0 errors! |
| `~8.1 s` | `rows=0`, `banner=None`, `r0=None` | SPA clears the catalog table to fetch uploaded-file SKUs |
| `~10.0 s` | `rows=25`, `nonEmptyT=0`, `banner='(28) SKUs...'`, `r0='CJBHNSNS03843-BLACK-VELVET-44'` | **Stage A** rendered (rows exist, but packing templates are empty placeholders) |
| `~11.6 s` | `rows=25`, `nonEmptyT=25`, `banner='(28) SKUs...'`, `r0='CJBHNSNS03843-BLACK-VELVET-44'` | **Stage B** complete — truly settled |

**Fix implemented in `fix_fba_prep.py`:** After `page.goto`, wait for `networkidle` (best-effort) and require **two consecutive fully hydrated snapshots 4.5 s apart** with identical `(rows, firstSku, bannerText)` and `nonEmptyT === templates.length`.

### Trap B — Transient `"Packing template needed first"` Placeholder (Stage A → Stage B)

- Whenever rows render (initial load, clicking `"Show SKUs with errors"`, or clicking `Next >`), Seller Central renders rows in two stages:
  - **Stage A:** `<div data-testid="packing-template"></div>` is completely **empty** (`innerHTML.trim() === ""`) and `[data-testid="sku-row-col-action-info"]` displays placeholder text `"Packing template needed first"`.
  - **Stage B (2–4 s later):** The packing-details API populates `<div data-testid="packing-template">` (e.g., `Individual units`) and replaces `"Packing template needed first"` with the real status (`sku-action-info-prep-missing-link` `"Prep category is missing"` or `"Prep not required"`).
- **Fix implemented in `fix_fba_prep.py`:** Every load/filter/pagination wait enforces `templates.every(t => t.innerHTML.trim() !== '')` before scanning rows.

---

## 5. Live Validation Log (`wfa3480267-dc72-4418-9078-17beed825f10`, Dec 14, 2026)

- **Starting state:** `(54) SKUs from the uploaded file have errors.` (all 54 were `"Prep category is missing"`, across 3 pages of 25 / 25 / 4).
- **Single-SKU manual/probe verification:** Fixed `CJBHNSNS28809-APRICOT-8CM-45` (`54 → 53`), `CJBHNSNS28809-APRICOT-8CM-46` & `47` (`53 → 51`), and profiled `CJBHNSNS28809-BLACK-8CM-44` (`51 → 50`, **5.18 s** foreground cycle).
- **Batch 1 (`fix_fba_prep.py`):** Fixed 22 remaining SKUs on Page 1 (`50 → 28`, 0 errors).
- **Batch 2 (cold-start `fix_fba_prep.py` with settle loop):**
  - `[init]` settled cleanly at `(28) SKUs from the uploaded file have errors.`, `prep_missing_on_page1=25`.
  - 1 transient dropdown timeout on SKU #1 auto-recovered cleanly via reload.
  - Cleared all 25 SKUs on Page 1 (`28 → 3`), auto-reloaded (`[refresh #1] banner='(3)...' rows=3 prep_missing_on_page1=3`), cleared the final 3 SKUs (`3 → 2 → 1 → None`), auto-reloaded (`[refresh #2] banner=None`), and exited cleanly with **0 errors remaining** across the entire workflow.
