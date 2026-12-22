---
name: temu-vat-reports
description: Download monthly Temu EU VAT Transactions Reports (CSV) from Temu Seller Center across all brands and active EU marketplaces into /home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/temu-vat-reports/YYYY/, skipping (country, brand) pairs with no sales.
---

# Download Temu EU VAT Reports (`temu-vat-reports`)

This skill (`/home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/temu-vat-reports`) documents and automates downloading monthly **Temu VAT Transactions Report** CSV files from `https://seller-eu.temu.com/tax-document-library.html` into `/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/temu-vat-reports/<YYYY>/`.

## Prerequisites

1. Google Chrome is running with remote debugging enabled (`chrome://inspect/#remote-debugging` → `/home/cedric/.config/google-chrome/DevToolsActivePort`) and logged in to `https://seller-eu.temu.com/tax-document-library.html`.
2. The persistent single-Allow CDP daemon (`/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py`) is running (`serve`), listening on `/tmp/create_page_chrome_daemon.sock`.
   - Check with:
     ```bash
     python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py ping
     ```
   - If not running, start it in the background (click Chrome's native **Allow** prompt once):
     ```bash
     python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py serve 300000
     ```

## Output Directory & File Naming Convention

Destination root: `/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/temu-vat-reports/<YYYY>/`

| Brand (Store) | Country (`MARKETPLACE`) | Output Filename Pattern | Example |
| --- | --- | --- | --- |
| `Icinger Power` (first/default store) | `FR` | `temu-vat-eu-<YYYY>-<MM>.csv` | `temu-vat-eu-2026-11.csv` |
| Any other `(country, brand)` pair | `<cc>` (lowercase) | `temu-vat-eu-<cc>-<brand_slug>-<YYYY>-<MM>.csv` | `temu-vat-eu-de-musuly-2026-11.csv`, `temu-vat-eu-it-musuly-2026-10.csv`, `temu-vat-eu-de-pradize-2026-09.csv`, `temu-vat-eu-fr-pradize-2026-12.csv` |

- `brand_slug` is the lowercase hyphenated store name (`Icinger Power` → `icinger-power`, `Musuly` → `musuly`, `Pradize` → `pradize`).
- Temu's raw downloaded filename is `{CC}-{YYYY}-{MM}-{epoch_ms}-VAT-REPORT.csv` (e.g., `DE-2026-11-1797937691042-VAT-REPORT.csv`) and must always be renamed to the target convention above.
- Temu makes the previous month's VAT report available on or before the **6th day of the current month**.

## Critical Portal Switching Rule (Country First, Brand Second)

On `https://seller-eu.temu.com`, the top-right bar has two separate switchers:

1. **Country / Marketplace & Language switcher** (`[class*="-xLAjgVe"]`, showing country flag + UI language + support code):
   - Opens a `[data-testid="beast-core-portal"]` popover listing **`Currently active markets`** (currently `DE`, `FR`, `IT`, `ES`) above `Expand to new markets`, plus UI `Language` on the right.
   - **Switching marketplace country ALWAYS resets the active store/brand back to `Icinger Power` (the default store).**
2. **Store / Brand switcher** (`#mms-layout-user-setting` / `[class*="1X16aH-J"]` → `Switch` button `div.WMVj9Bqs` → `[data-testid="beast-core-modal"]` store cards `Icinger Power`, `Musuly`, `Pradize`):
   - **Switching brand PRESERVES the currently selected marketplace country.**

**Mandatory iteration order:**
- **Outer loop = Country (`Currently active markets` only)** → **Inner loop = Brand**.
- Always verify BOTH the top-right country flag AND the store name (`[class*="1X16aH-J"]`) after every switch before checking sales or requesting/downloading a report.
- UI language (`EN`, `FR`, `DE`, etc.) does **not** change CSV header language: Temu always generates the VAT CSV headers and localized dates in the **marketplace country's language** (`FR` → French, `DE` → German, `IT` → Italian, `ES` → Spanish). Keeping UI language as `EN` keeps all DOM labels consistent across switches.

## Skip-Without-Sales Policy (Two Layers)

Temu still generates a valid **header-only CSV (0 data rows, ~812–838 bytes)** if you click **Request report** on a `(country, brand)` pair with zero sales. Avoid creating empty files using two layers:

1. **Layer 1 — Modal-free sales pre-check on `https://seller-eu.temu.com/analytics-store.html`**:
   - Unlike `/orders.html` (which pops up stacked courier announcement modals), `/analytics-store.html` has zero popups.
   - Select `By month` → `<MM>/<YYYY>` → `Apply` (or `By year` first to skip pairs with `0` annual orders immediately) and read `Orders` and `Base price sales`.
   - Skip requesting a VAT report when `Orders == 0` for the target month (unless you explicitly suspect a return-only credit-note month from an order in the prior month).
2. **Layer 2 — Post-download CSV content validation**:
   - Always download to a temporary file first and parse with Python `csv.reader`.
   - **Discard and skip saving** if `data_rows == 0`.
   - Use `--require-invoice` (optional; default checks `data_rows > 0` and reports invoiced vs un-invoiced row counts) when you also want to skip months containing only canceled-before-shipment orders whose `INVOICE NUMBER` column is empty (which `AmzBooks`'s `ImporterFileTemuVatEu` ignores).

## Decoupled Workflow (Request → Wait 1–3 min → Download)

Newly requested VAT reports on Temu start in `Processing` status and typically take **1–3 minutes** to transition to `Succeeded` (and later expire after several weeks). The driver `/home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/temu-vat-reports/download_temu_vat_reports.py` supports both decoupled steps and an all-in-one `sync`:

### 1. Scan all active `(country, brand)` pairs for a month (read-only)

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/temu-vat-reports/download_temu_vat_reports.py \
  scan --month 2026-11
```

### 2. Request missing reports for pairs with sales

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/temu-vat-reports/download_temu_vat_reports.py \
  request --month 2026-11
```

### 3. Download ready (`Succeeded`) reports (validates non-empty rows & renames)

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/temu-vat-reports/download_temu_vat_reports.py \
  download --month 2026-11
```

### 4. All-in-one monthly sync (scan → request missing → wait → download)

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/temu-vat-reports/download_temu_vat_reports.py \
  sync --month 2026-12 --wait-secs 180
```

### Useful CLI Flags

- `--output-dir PATH`: Override default `/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/temu-vat-reports`.
- `--countries FR,DE,IT,ES`: Restrict scan/request/download to specific ISO country codes (default: dynamically read `Currently active markets`).
- `--brands "Icinger Power,Musuly,Pradize"`: Restrict to specific stores (default: dynamically read from `Switch stores` modal).
- `--pairs DE:Musuly,IT:Musuly`: Operate directly on explicit `CC:Brand` pairs (skips analytics scan in `request`/`download`).
- `--require-invoice`: Skip saving CSVs where every row has an empty invoice-number column (e.g., canceled-before-shipment orders).
- `--force`: Re-request or overwrite existing local CSV files.

See [NOTES.md](file:///home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/temu-vat-reports/NOTES.md) for verified DOM selectors, CSV schema evolution across FR/DE/IT, `AmzBooks` compatibility findings, and dated audit logs.
