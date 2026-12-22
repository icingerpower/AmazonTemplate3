# Temu EU VAT Reports — Technical Notes & Audit Log

Reference notes for `/home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/temu-vat-reports/SKILL.md` and `/home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/temu-vat-reports/download_temu_vat_reports.py`.

---

## 1. Report Format & Schema Analysis

Analyzed all 18 pre-existing files in `/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/temu-vat-reports/{2025,2026}` plus the 2 newly downloaded files (`2026-12-22`).

### File properties

- **Encoding**: UTF-8 without BOM (`bom=False`), CRLF line endings (`\r\n`), comma-delimited (`,`), double-quote escaped (`"`).
- **Decimal format**: European comma decimals inside quotes (e.g., `"11,09"`, `"-28,86"`).
- **Raw download filename from Temu**: `{CC}-{YYYY}-{MM}-{epoch_ms}-VAT-REPORT.csv`, e.g.:
  - `DE-2026-11-1797937691042-VAT-REPORT.csv`
  - `IT-2026-10-1797937811148-VAT-REPORT.csv`
  - `FR-2026-08-1797937931058-VAT-REPORT.csv`
- **Localization rule (verified live 2026-12-22)**: Even when Seller Center UI language is set to `EN`, Temu always writes the CSV header row and date strings in the **marketplace country's language**:
  - `FR`: `N° DE COMMANDE`, dates like `10 nov. 2026`, `27 août 2026`
  - `DE`: `BESTELLNUMMER`, dates like `27. Nov. 2026`, `6. Okt. 2026`
  - `IT`: `ID ORDINE`, dates like `27 ott 2026`
- **Empty (zero-sales) files**: Temu still generates a 1-line header-only CSV (`812` bytes for DE, `838` bytes for IT) when requested for a month with no transactions (e.g., legacy `temu-vat-eu-de-musuly-2026-08.csv` and `temu-vat-eu-de-pradize-2026-08.csv`).
- **Transaction types**: Column 5 (`TYPE DE VENTE` / `VERKAUFSART` / `TIPO DI VENDITA`) is always lowercase English `sales` or `return` across FR, DE, and IT reports.
- **Un-invoiced rows**:
  - Orders paid and canceled/returned before shipment appear as a paired `sales` + `return` with empty `ID DE FACTURE` / `RECHNUNGSNUMMER` / `ID FATTURA` (e.g., `FR/Musuly 2026-08` `PO-069-08969691029111865`; `DE/Musuly 2026-11` `PO-076-15842372839030069` and `PO-076-13457587303032507`).
  - Month-end orders (e.g., paid Nov 30, 2026 on `Icinger Power / FR` `PO-069-20350842040950330`) may also have an empty invoice ID if invoiced in the next month.

### Column evolution (24 → 25 columns) & `AmzBooks` compatibility notes

- **2025-11 through 2026-02**: 24 columns (no `DATE DE FACTURE` column at the end).
- **2026-03 onwards**: 25 columns (added final column `DATE DE FACTURE` / `Rechnungsdatum` / `DATA DELLA FATTURA`).
- **Trailing space quirk**: Column 9 (departure country) always contains a trailing space inside quotes (`"PAYS DE DÉPART DE LA TRANSACTION "`, `"HERKUNFTSLAND DER TRANSAKTION "`, `"PAESE DI PARTENZA TRANSAZIONE "`).
- **Heads-up for `/home/cedric/Applications/AmzBooks/AmzBooksLib/orders/ImporterFileTemuVatEu.cpp`**:
  1. **French subsidy header rename (from 2026-03)**: Column 12 changed from `PRIX DE LA SUBVENTION (HORS TVA)` to `MONTANT DE LA SUBVENTION POUR L'ARTICLE (HORS TVA)` (and col 18 from `MONTANT DE LA TVA DE LA SUBVENTION` to `MONTANT DE LA TVA SUR LA SUBVENTION DE L'ARTICLE`). `ImporterFileTemuVatEu.cpp` currently checks `"PRIX DE LA SUBVENTION (HORS TVA)"`.
  2. **German subsidy header rename (observed in 2026-11)**: Column 12 changed from `ZUSCHUSSPREIS (OHNE UST.)` (in `2026-10`) to `PREIS DES ARTIKELZUSCHUSSES (OHNE MEHRWERTSTEUER)` (in `2026-11`). `ImporterFileTemuVatEu.cpp` currently checks `"ZUSCHUSSPREIS (OHNE UST.)"`.
  3. **Actual Italian headers (observed in `temu-vat-eu-it-musuly-2026-10.csv`)**: Differ from the guessed Italian aliases currently in `ImporterFileTemuVatEu.cpp`:
     - Actual col 1: `ID ORDINE` (code expects `NUMERO D'ORDINE`)
     - Actual col 2: `PUNTO VENDITA` (code expects `MERCATO`)
     - Actual col 4: `DATA DI PAGAMENTO ORDINE` (code expects `DATA DI PAGAMENTO DELL'ORDINE`)
     - Actual col 6: `SKU FORNITORE` (code expects `SKU DEL VENDITORE`)
     - Actual col 9: `"PAESE DI PARTENZA TRANSAZIONE "` (code expects `PAESE DI PARTENZA DELLA TRANSAZIONE`)
     - Actual col 10: `PAESE DI ARRIVO TRANSAZIONE` (code expects `PAESE DI ARRIVO DELLA TRANSAZIONE`)
     - Actual col 12: `PREZZO DEL CONTRIBUTO DELL’ARTICOLO (IVA ESCLUSA)` (note curly apostrophe `’`, code expects `PREZZO DEL SUSSIDIO (IVA ESCLUSA)`)
     - Actual col 13: `PREZZO DEL CONTRIBUTO ALLE SPESE DI SPEDIZIONE (IVA ESCLUSA)`
     - Actual col 14: `PREZZO DELLA SPEDIZIONE (IVA ESCLUSA)` (code expects `PREZZO DI SPEDIZIONE (IVA ESCLUSA)`)
     - Actual col 23: `ID FATTURA` (code expects `NUMERO FATTURA`)

---

## 2. Verified Live DOM Selectors & UI Gotchas (`seller-eu.temu.com`)

### Top-right switchers

- **Country / Language button**: `[class*="-xLAjgVe"]`
  - **CSS module hash difference across pages**: On `/tax-document-library.html` the class is `-xLAjgVe`; on `/orders.html` it is `_-xLAjgVe`. Always use `[class*="-xLAjgVe"]` (and `[class*="LRYWV6pi"]` for UI language text, `[class*="1X16aH-J"]` for store name).
  - **Flag icon URLs** (strip query string `?imageMogr2/...`):
    - `DE`: `https://aimg.kwcdn.com/upload_aimg/temu/af7b7479-f0da-41ff-8c42-c95d5df23074.png.slim.png`
    - `FR`: `https://aimg.kwcdn.com/upload_aimg/temu/d97e15e1-b9e7-49d4-af24-6bb8f8aeb0f8.png.slim.png`
    - `IT`: `https://aimg.kwcdn.com/upload_aimg/temu/2e101239-a726-4c20-b612-f2ab453adb2d.png.slim.png`
    - `ES`: `https://aimg.kwcdn.com/upload_aimg/temu/41f64098-fbdd-454d-bb8a-e27141e0de5a.png.slim.png`
  - **Popover toggle quirk**: Pressing `Escape` does **not** close `beast-core-portal` popovers on Temu. Check if `[data-testid="beast-core-portal"] [class*="3SKUbd9S"]` has `getBoundingClientRect().width > 10` before clicking `[class*="-xLAjgVe"]`, otherwise a second click closes it.
  - **Active markets section**: Inside `[class*="3SKUbd9S"] > div:first-child`, items between header `Currently active markets` and `Expand to new markets` are the opened marketplaces (`DE`, `FR`, `IT`, `ES` for all 3 brands).
- **Store / Brand switcher**:
  - Click `#mms-layout-user-setting [class*="1X16aH-J"]` to open the account tooltip portal.
  - Inside that portal, the `Switch` button (`div.WMVj9Bqs[role="button"]`) can sit near or past the right edge of a 1745px viewport, causing Playwright's actionability check to time out if clicked normally. Click it via JS (`el.click()`) or `force=True`.
  - Clicking `Switch` opens `[data-testid="beast-core-modal"]` (`Switch stores`) with store cards (`[role="button"]`, class `Om_6uxpu`, excluding `Add a new store` which has `_3twmlCVK`): `Icinger Power`, `Musuly`, `Pradize`.
  - Close icon of the `Switch stores` modal is `.giFsLzYy` (`Escape` does not close it).
- **Verified state-machine rule**:
  - Switching **country** (`[class*="-xLAjgVe"]`) reloads the page and **resets the active brand to `Icinger Power`**.
  - Switching **brand** (`Switch stores` modal) reloads the page and **preserves the active country**.
  - Therefore always switch **country first**, then **brand second**, and verify both header values after every switch.
- **Transient `/no-auth.html`**: Rapid consecutive switches can occasionally land on `https://seller-eu.temu.com/no-auth.html`. Navigating back to the target URL (`https://seller-eu.temu.com/tax-document-library.html` or `/analytics-store.html`) recovers immediately while staying logged in.

### Sales pre-check (`https://seller-eu.temu.com/analytics-store.html`)

- **Why `/analytics-store.html` over `/orders.html`**: `/orders.html` pops up multiple stacked `"Select couriers for 'confirm shipment'"` / `"DPD (RO)"` modals that intercept clicks; `/analytics-store.html` has **0 modals** and gives exact monthly `Orders` and `Base price sales`.
- **Hidden tab panes quirk**: Temu keeps hidden copies of `.xiqxwrCW` and `Apply` buttons in inactive tab panes (`Traffic`, `Post purchase`). Always scope Playwright locators with `>> visible=true` (e.g., `.xiqxwrCW >> visible=true`, `[role="button"]:has-text("Apply") >> visible=true`, `input[data-testid="beast-core-monthPicker-htmlInput"] >> visible=true`).
- **Granularity dropdown**: Click `.xiqxwrCW >> visible=true` → `[data-testid="beast-core-portal"] li[role="option"]` with `By year` (fast full-year zero check) or `By month` (exact monthly check).
- **Why `Seller tax invoice` (tab 1 of `tax-document-library.html`) is not sufficient alone**: It shows the legal entity name (`Icinger Power`, `FR72801527607`) across all 3 stores (so you cannot tell which brand made the sale), and service-fee invoice dates reflect settlement month rather than order payment month (e.g., `IT/Musuly` order on `27 ott 2026` produced an `IT` service-fee invoice dated `Dec 3, 2026`, while `IT/Musuly 2026-11` VAT report had `0` rows).

### VAT transactions report tab (`https://seller-eu.temu.com/tax-document-library.html`)

- **Tab index**: `[data-testid="beast-core-tab-itemLabel"]` index `2` (`VAT transactions report`).
- **Month picker**: `input[data-testid="beast-core-monthPicker-htmlInput"]` (value format `YYYY/MM`, e.g. `2026/11`).
  - Clicking it opens `[data-testid="beast-core-monthPicker-dropdown-contentRoot"]`.
  - Month labels are `Jan`, `Feb`, `Mar`, `Apr`, `May`, **`June`** (note 4 letters!), `Jul`, `Aug`, `Sep`, `Oct`, `Nov`, `Dec`.
  - Year prev/next buttons: `[data-testid="beast-core-icon-left"]` / `[data-testid="beast-core-icon-right"]`.
- **Request button**: `[role="button"]` with text `Request report`.
- **Generation latency**: Reports appear immediately in `table tbody tr` with Status `Processing` and typically flip to `Succeeded` after **~1–3 minutes**. Older reports eventually show Status `expired` and Action `-`.
- **Status refresh button**: `svg._31IbW6Ko` in the `Status` column header (or reload the tab).
- **Download button**: Inside the matching `table tbody tr` (where column 1 `Date range covered` starts with e.g. `Nov 1, 2026` and column 4 `Status` is `Succeeded`), click `[role="button"], button, a` with text `Download report` inside `page.expect_download()`.

---

## 3. Dated Audit Log

### 2026-12-22 — Full 2026 12-pair scan & download of 2 missing files

Scanned all 3 brands (`Icinger Power`, `Musuly`, `Pradize`) × all 4 `Currently active markets` (`FR`, `DE`, `IT`, `ES`) on `/analytics-store.html` (full year `2026` + monthly `Aug`–`Nov` + `Dec` check on `FR/Pradize`):

| Country | Brand | 2026 Total Orders | Aug | Sep | Oct | Nov | Dec (MTD Dec 22) | Status / Action |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| `FR` | `Icinger Power` | 202 | 17 | 12 | 11 | 12 | — | Already have `temu-vat-eu-2026-01.csv` .. `2026-11.csv` |
| `DE` | `Icinger Power` | 0 | 0 | 0 | 0 | 0 | 0 | Skipped (no sales) |
| `IT` | `Icinger Power` | 0 | 0 | 0 | 0 | 0 | 0 | Skipped (no sales) |
| `ES` | `Icinger Power` | 0 | 0 | 0 | 0 | 0 | 0 | Skipped (no sales) |
| `DE` | `Musuly` | 11 | 0 | 2 | 1 | **6** | 2 | Have `08` (empty), `09`, `10`. **Downloaded missing `temu-vat-eu-de-musuly-2026-11.csv`** (2,976 B, 11 rows: 7 invoiced + 4 canceled) |
| `DE` | `Pradize` | 1 | 0 | 1 | 0 | 0 | 0 | Have `08` (empty), `09`. Oct/Nov = 0 orders (skipped) |
| `IT` | `Musuly` | 1 | 0 | 0 | **1** | 0 | 0 | **Downloaded missing `temu-vat-eu-it-musuly-2026-10.csv`** (1,045 B, 1 invoiced row `INV-IT-OSS-3308066-SIM-2026-1`). Verified `IT/Musuly 2026-11` has 0 rows (discarded) |
| `IT` | `Pradize` | 0 | 0 | 0 | 0 | 0 | 0 | Skipped (no sales) |
| `ES` | `Musuly` | 0 | 0 | 0 | 0 | 0 | 0 | Skipped (no sales) |
| `ES` | `Pradize` | 0 | 0 | 0 | 0 | 0 | 0 | Skipped (no sales) |
| `FR` | `Musuly` | 1 | 1 | 0 | 0 | 0 | 0 | Inspected `FR/Musuly 2026-08`: 2 rows (`PO-069-08969691029111865`, bought Aug 26, canceled/returned Aug 27, empty invoice ID on both rows → 0 invoiced sales; not saved) |
| `FR` | `Pradize` | 1 | 0 | 0 | 0 | 0 | 1 | First order is in Dec 2026 (`29,99€`); report `temu-vat-eu-fr-pradize-2026-12.csv` will be available by Jan 6, 2027 |

- Note on pre-existing folder contents: `/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/temu-vat-reports/2026/` also contains two legacy 0-row August files (`temu-vat-eu-de-musuly-2026-08.csv`, `temu-vat-eu-de-pradize-2026-08.csv`), a LibreOffice lock file (`.~lock.temu-vat-eu-2026-06.csv#`), and an unrelated `.exe` (`wps_wid.cid-1901005953.1792682155.exe`); none were modified or deleted.
