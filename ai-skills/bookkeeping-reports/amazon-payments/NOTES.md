# Amazon Payment Reports — Technical Notes & Audit Log

Reference notes for `/home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments/SKILL.md` and `/home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments/download_amazon_payments.py`.

---

## 1. Regional Hosts, Marketplaces & Locale Formats (Verified Live 2026-12-22)

| Domain | Region | Seller Central Host | Switcher Label | Currency | UI Date Order | UI Money Format |
| --- | --- | --- | --- | --- | --- | --- |
| `com` | `na` | `https://sellercentral.amazon.com` | `United States` | `USD` | `M/D/YYYY` | `$1,234.56`, `-$332.71` |
| `ca` | `na` | `https://sellercentral.amazon.com` | `Canada` | `CAD` | `YYYY-MM-DD` | `$1,985.22`, `-$517.34` |
| `mx` | `na` | `https://sellercentral.amazon.com` | `Mexico` | `MXN` | `M/D/YYYY` | `MX$791.61`, `-MX$383.15` |
| `co.uk` | `eu` | `https://sellercentral.amazon.co.uk` | `United Kingdom` | `GBP` | `DD/MM/YYYY` | `£190.18`, `-£79.17` |
| `de` | `eu` | `https://sellercentral.amazon.co.uk` | `Germany` | `EUR` | `DD/MM/YYYY` | `€4,816.55`, `-€1,734.69` |
| `fr` | `eu` | `https://sellercentral.amazon.co.uk` | `France` | `EUR` | `DD/MM/YYYY` | `€4,852.70`, `-€134.83` |
| `it` | `eu` | `https://sellercentral.amazon.co.uk` | `Italy` | `EUR` | `DD/MM/YYYY` | `€1,299.84`, `-€1,380.28` |
| `es` | `eu` | `https://sellercentral.amazon.co.uk` | `Spain` | `EUR` | `DD/MM/YYYY` | `€579.39`, `-€35.77` |
| `nl` | `eu` | `https://sellercentral.amazon.co.uk` | `Netherlands` | `EUR` | `DD/MM/YYYY` | `€89.39`, `-€109.73` |
| `be` | `eu` | `https://sellercentral.amazon.co.uk` | `Belgium` | `EUR` | `DD/MM/YYYY` | `€412.91`, `-€243.89` |
| `ie` | `eu` | `https://sellercentral.amazon.co.uk` | `Ireland` | `EUR` | `DD/MM/YYYY` | `€25.42`, `-€15.63` |
| `se` | `eu` | `https://sellercentral.amazon.co.uk` | `Sweden` | `SEK` | `DD/MM/YYYY` | `1 833,20 kr`, `−790,50 kr` (Unicode minus `\u2212` + space thousands + comma decimal) |
| `pl` | `eu` | `https://sellercentral.amazon.co.uk` | `Poland` | `PLN` | `DD/MM/YYYY` | `2124,53 zł`, `-319,20 zł` (comma decimal) |
| `tr` | `eu` | `https://sellercentral.amazon.co.uk` | `Türkiye` | `TRY` | `DD/MM/YYYY` | `TRY 0.00`, `-TRY 35.47` |
| `jp` | `jp` | `https://sellercentral.amazon.co.jp` | `Japan` | `JPY` | `M/D/YYYY` | `¥1,599`, `-¥506` (integer, 0 decimals) |

- **Flat File V2 (`.txt`) locale differences**:
  - US (`com`): `YYYY-MM-DD HH:MM:SS UTC` and `.` decimals (`263.20`).
  - EU (`fr`, `de`, `es`, `it`, `nl`, `be`, `ie`): `DD.MM.YYYY HH:MM:SS UTC` and `,` decimals (`1823,43`).
  - UK / PL / SE / CA / MX: `DD.MM.YYYY HH:MM:SS UTC` and `.` decimals (`223.93`, `480.24`, `269.30`).
  - JP: `YYYY/MM/DD HH:MM:SS UTC` and `.` decimals (`1093.00`).
- **Amazon Currency Converter for Sellers**: Non-EUR stores (`se`, `pl`, `ca`, `mx`, `co.uk`, etc.) display a footer line `Final disbursement amount: EUR XX.XX` on the PDF statement. Matching all recent Aug–Dec 2026 bookkeeping files, filenames use the **local marketplace `Net Proceeds` currency** (e.g. `1042.70SEK`, `1491.98PLN`, `-517.34CAD`).

---

## 2. Verified Live DOM Selectors & UI Gotchas

### Marketplace switching
- **Current marketplace indicator**: `#ngstrim-gaps-account-switcher .dropdown-account-switcher-header-label-regional` (returns exact country name like `United States`, `Germany`, `Türkiye`).
- **Full-page switcher URL**: `{host}/account-switcher/default/merchantMarketplace` (always stay on the regional host for that marketplace; crossing regions from `.co.uk` to `Canada` redirects to `sellercentral.amazon.ca/ap/signin`).
- **Leaf-label gotcha**: `.full-page-account-switcher-account` index `0` is the outer account container holding all country names concatenated. Always click the leaf `.full-page-account-switcher-account-label` whose exact trimmed text (with trailing `(current)` stripped) equals `switcher_name`, then click `.full-page-account-switcher-footer kat-button[variant="primary"]` (`Select Account`) and wait until the URL leaves `account-switcher` and `ssoResponse`.
- **Direct URL parameter**: `?mons_sel_mkid=...` on `/payments/past-settlements` does **not** switch the active marketplace (ignored by Seller Central).

### Past Settlements (`/payments/past-settlements`)
- **Account Type dropdown**: `kat-dropdown[name="accountType"]`
  - `.options` property exposes `[{"name": "Standard Orders", "value": "PAYABLE"}, {"name": "Invoiced Orders", "value": "INVOICING"}]` on `.com` (and `PAYABLE` only on EU/CA/MX/JP as of `2026-12-22`).
  - Inside `dd.shadowRoot`, options are `<kat-option role="option" value="PAYABLE">` / `<kat-option role="option" value="INVOICING">` — match on the **`value`** attribute (NOT `data-value`).
  - Changing `accountType` does **not** reload the table until you click `kat-button[label="Search"]` / `kat-button.search-button`.
- **Table rows (`table tr`, skip header index 0)**:
  - Col 0: `Statement Period` (`... – Present` for open period; always read row 0's Col 1 to detect whether the most recently closed period's negative balance was `Paid to Amazon` vs rolled over!).
  - Col 1: `Beginning Balance` (either `$0.00`, `-$3.33`, `€122.28`, or `Amount Carried Forward : -$332.71 Paid to Amazon : $332.71`).
  - Col 4: `Expenses`.
  - Col 5: `Others` (= `Account Level Reserve`).
  - Col 6: `Payout Amount`.
  - Col 7: `kat-dropdown-button` (primary button inside `shadowRoot`: `button.button` = `Download Flat File V2`, triggers native download `<reportId>.txt`), or `kat-button[label="Request Report"]` on older settlements (> ~90 days).

### Statement View (`/payments/dashboard/index.html`) & PDF Generation
- **Dropdowns**: Three `kat-dropdown` elements exist on Statement View:
  1. Funds Available (`AvailableNow` / `AvailableAtSettlementPeriodEnd`) — ignore.
  2. Account Type — identify by `.options` containing `PAYABLE` / `INVOICING`.
  3. Settlement Period — identify by `.options` containing `–` (en-dash).
- **Print-ready DOM**: Seller Central pre-renders the exact print layout inside `.print-margin` (`.print-primary-breakdown`, `.print-secondary-breakdown`, `.print-tertiary-breakdown`, `.group-messages`).
- **PDF generation**: Chrome CDP `Page.printToPDF({"displayHeaderFooter": True, "printBackground": False, "preferCSSPageSize": True})` renders a clean 1-page `Payment Statement` PDF visually identical to manual Chrome Print-to-PDF (including header timestamp, `Amazon` title, footer URL, and `1/1` page counter).
- **Return-to-past-settlements gotcha**: Always check `"/payments/past-settlements" in page.url` (not just `"/payments/"`), since Statement View is also under `/payments/dashboard/index.html`.

---

## 3. Timezone Continuity & `check_amz_payments.py` Notes

- **UTC+7 vs `Europe/Paris` 1-day shift**: Earlier reports downloaded by a freelancer in UTC+7 shifted late-UTC settlements (`ca` ~21:02 UTC, `mx` ~21:02 UTC, `be` ~21:23 UTC, `com` Invoiced ~20:11 UTC) by `+1 day` compared to `Europe/Paris`.
  - `download_amazon_payments.py` matches existing local files within `±1 day`, preserves existing filename dates when repairing/overwriting an existing period, and clamps a newly downloaded period's start date to `prev.fn_end` when `prev.fn_end == ui_start + 1 day` and `prev.txt_meta.end_utc_date == ui_start`. Subsequent periods then continue cleanly on `Europe/Paris` dates with zero overlap and zero gap.
- **Update to `/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/check_amz_payments.py` (`.com` stream classification, `cross_period_scope_v5`)**:
  - Previously, `check_amz_payments.py::_timeline_stream_for` split `.com` into `"standard-settlement"` vs `"invoiced-orders"` solely by `parsed["has_balances"]`, which broke once `.com` Standard Orders stopped holding an Account Level Reserve in May 2026.
  - Updated on `2026-12-22` to read `Account Type` (`Invoiced Orders` vs `Standard Orders`) directly from page 1 of the PDF via `pdftotext`, falling back to period duration (`<= 16` days = `standard-settlement`, `> 16` days = `invoiced-orders`) for image-only/raster PDFs. All 2026 reports now pass with `0` invalid files, `0` timeline issues, and `0` amount issues.

---

## 4. Dated Audit Log

### 2026-12-22 — Initial Skill Creation, Parity Test & Full Sync (`--since 2026-10-25`)

1. **Existing-report re-download parity test**:
   - Re-downloaded `com` Standard Orders `11/11/2026 – 11/25/2026` (`--force`) to a scratch folder.
   - Verified 100% character-for-character PDF filename match (`payment_com_2026_11_11__to__2026_11_25__expenses-2258.91USD__refunded-expenses-288.56USD__263.20USD.pdf`) and 100% byte-for-byte `.txt` match (`273,705` bytes, `0` diff).
2. **Full 15-marketplace sync (`--since 2026-10-25`)**:
   - Evaluated **54** closed settlement periods across all 15 marketplaces (`com`, `ca`, `mx`, `co.uk`, `de`, `fr`, `it`, `es`, `nl`, `be`, `ie`, `se`, `pl`, `tr`, `jp`): **36** already up to date, **18** downloaded/repaired with **0 errors**:
   - **Missing `.com` Invoiced Orders downloaded (1 pair)**:
     - `payment_com_2026_08_04__to__2026_11_09.txt` (`settlement-id=27044894361`) + `payment_com_2026_08_04__to__2026_11_09__expenses-22.91USD__refunded-expenses-0.35USD__32.12USD.pdf`
   - **Newly closed Dec 2026 settlements downloaded (13 pairs)**:
     - `com`: `2026_11_25__to__2026_12_09` (`-332.71USD`, confirmed `Paid to Amazon` in open period)
     - `ca`: `2026_11_26__to__2026_12_09` (`-517.34CAD`, confirmed `Paid to Amazon` in open period; start clamped `2026-11-25→2026-11-26` for TZ continuity)
     - `mx`: `2026_11_26__to__2026_12_09` (`455.42MXN`; start clamped `2026-11-25→2026-11-26`)
     - `co.uk`: `2026_11_26__to__2026_12_10` (`71.49GBP`)
     - `de`: `2026_11_26__to__2026_12_10` (`2154.92EUR`)
     - `fr`: `2026_11_26__to__2026_12_10` (`balance-begin-122.28EUR__balance-end-134.83EUR`, `1823.43EUR`)
     - `it`: `2026_11_26__to__2026_12_10` (`1299.84EUR`)
     - `es`: `2026_11_26__to__2026_12_10` (`balance-begin-34.59EUR__balance-end-35.77EUR`, `579.39EUR`)
     - `nl`: `2026_12_03__to__2026_12_17` (`89.39EUR`)
     - `be`: `2026_12_05__to__2026_12_18` (`412.91EUR`; start clamped `2026-12-04→2026-12-05`)
     - `ie`: `2026_12_04__to__2026_12_18` (`25.42EUR`)
     - `se`: `2026_12_02__to__2026_12_16` (`1042.70SEK`)
     - `pl`: `2026_12_07__to__2026_12_21` (`1491.98PLN`)
   - **Existing corrupt/mismatched files repaired (4 files)**:
     - `com` `2026_10_28__to__2026_11_11.txt`: replaced duplicate `28007717641` with genuine `27887411011` (`1639.81USD`).
     - `fr` `2026_11_12__to__2026_11_26`: replaced `balance-end-0EUR` PDF with `balance-end-122.28EUR`.
     - `es` `2026_11_12__to__2026_11_26`: replaced `balance-end-0EUR` PDF with `balance-end-34.59EUR`.
     - `es` `2026_10_15__to__2026_10_29`: replaced `balance-begin-30.64EUR__balance-end-0EUR` PDF with `balance-begin-33.64EUR__balance-end-33.64EUR`.
   - **Inactive marketplaces confirmed**:
     - `jp`: last closed period `2026-07-02..2026-07-16` (already saved); `7/16/2026 – Present` is `¥0`.
     - `tr`: last closed period `2026-01-07..2026-02-04` (already saved); `04/02/2026 – Present` is `TRY 0.00`.
3. **Post-sync verification**:
   - Local audit: `0` pair issues, `0` invalid PDF filenames, `0` cross-period amount issues, `0` timeline issues across all 14 non-`.com` marketplaces.
   - Idempotency re-scan on `com,fr,es` (`--since 2026-10-25`): `13/13 OK`, `0 needs_action`.
