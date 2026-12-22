---
name: amazon-payments
description: Download Amazon Seller Central settlement reports (.txt Flat File V2) and Payment Statement PDFs (.pdf) across all NA, EU/UK, and JP marketplaces and all Account Types (Standard Orders and Invoiced Orders) into /home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/amazon-payments/YYYY/.
---

# Download Amazon Payment Reports (`amazon-payments`)

This skill (`/home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments`) documents and automates downloading Amazon Seller Central payment settlement reports (both **Flat File V2 `.txt`** from `/payments/past-settlements` and printed **Payment Statement `.pdf`** from `/payments/dashboard/index.html`) into `/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/amazon-payments/<YYYY>/`.

## Prerequisites

1. Google Chrome is running with remote debugging enabled (`chrome://inspect/#remote-debugging` → `/home/cedric/.config/google-chrome/DevToolsActivePort`) and logged in to Seller Central on the regional hosts you want to sync:
   - **NA**: `https://sellercentral.amazon.com/payments/past-settlements` (`com`, `ca`, `mx`)
   - **EU / UK**: `https://sellercentral.amazon.co.uk/payments/past-settlements` (`co.uk`, `de`, `fr`, `it`, `es`, `nl`, `be`, `ie`, `se`, `pl`, `tr`)
   - **JP**: `https://sellercentral.amazon.co.jp/payments/past-settlements` (`jp`)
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

Destination root: `/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/amazon-payments/<YYYY>/`
where `<YYYY>` is the **settlement end date's year** (matching `AmzBooks`'s `PurchaseAmzPaymentsManager::getRelativePath`).

Each closed settlement period produces **two files**:

1. **Flat File V2 settlement report (`.txt`)**:
   ```
   payment_<domain>_<YYYY_MM_DD>__to__<YYYY_MM_DD>.txt
   ```
2. **Printed Payment Statement (`.pdf`)**:
   ```
   payment_<domain>_<YYYY_MM_DD>__to__<YYYY_MM_DD>[__balance-begin-<amt><CUR>__balance-end-<amt><CUR>]__expenses-<amt><CUR>[__refunded-expenses-<amt><CUR>]__<paid><CUR>.pdf
   ```

### Exact Filename Rules (Verified against `check_amz_payments.py` & `AmzBooks`)

- **No spaces** anywhere in filenames.
- **`<domain>`** ∈ `{com, ca, mx, co.uk, de, fr, it, es, nl, be, ie, se, pl, tr, jp}`.
- **`balance-begin` / `balance-end`** (optional pair — include **both** if either is non-zero, omit **both** if both are zero):
  - `balance-begin` = effective beginning balance (`abs(Beginning Balance)`). When `Amount Carried Forward` and `Paid to Amazon` both appear and cancel to `0`, `balance-begin` is `0` (not the carried-forward figure).
  - `balance-end` = `abs(Account Level Reserve)` from the statement (`0` if no reserve is held at settlement end).
  - Both amounts are always **unsigned** in the filename (`balance-begin-122.28EUR__balance-end-134.83EUR`).
- **`expenses`** (mandatory): `abs(Expenses)` from the statement (`expenses-0.00EUR` if zero).
- **`refunded-expenses`** (optional): include only when `Refunded expenses` is non-zero (`abs(Refunded expenses)`).
- **`<paid><CUR>`** (mandatory final segment, signed):
  - Uses the **local marketplace currency** (`Net Proceeds`, e.g. `USD`, `CAD`, `MXN`, `GBP`, `EUR`, `SEK`, `PLN`, `TRY`, `JPY`; integer for `JPY`, 2 decimals for all others).
  - **Negative payout rollover rule**: When `Net Proceeds < 0`, inspect the immediately following settlement period (including the open `... – Present` row):
    - If the next period shows `Paid to Amazon`, Amazon actually charged the card/bank → keep the signed negative amount (e.g. `__-332.71USD.pdf`, `__-517.34CAD.pdf`).
    - If the next period shows a matching negative `Beginning Balance` with **no** `Paid to Amazon`, Amazon rolled the debt into the next period → write `0.00<CUR>` (or `0JPY`) so the amount is not double-counted.

## Critical Seller Central Rules

1. **Stay on the regional host when switching marketplaces**:
   - Use `https://sellercentral.amazon.com/account-switcher/default/merchantMarketplace` for `United States`, `Canada`, `Mexico`.
   - Use `https://sellercentral.amazon.co.uk/account-switcher/default/merchantMarketplace` for all EU/UK stores (`United Kingdom`, `Germany`, `France`, `Italy`, `Spain`, `Netherlands`, `Belgium`, `Ireland`, `Sweden`, `Poland`, `Türkiye`).
   - Use `https://sellercentral.amazon.co.jp` for `Japan`.
   - Switching to a marketplace outside the current host's region triggers an SSO redirect to `/ap/signin`.
   - Always click the **leaf** `.full-page-account-switcher-account-label` (not the parent wrapper), confirm with `Select Account`, wait for SSO to settle, and assert `#ngstrim-gaps-account-switcher .dropdown-account-switcher-header-label-regional` matches the target country.
2. **Iterate ALL Account Types (Standard Orders AND Invoiced Orders)**:
   - On `/payments/past-settlements`, dynamically read `kat-dropdown[name="accountType"]` options (`PAYABLE` = Standard Orders, `INVOICING` = Invoiced Orders — present on `.com` and checked dynamically on every marketplace).
   - After changing `accountType`, you **must** click the `Search` button (`kat-button.search-button`) for the table to reload.
3. **Timezone continuity & deduplication**:
   - Existing files downloaded from UTC+7 may have dates shifted by `+1 day` relative to `Europe/Paris` on late-UTC settlements (`ca`, `mx`, `be`, `com` Invoiced).
   - The driver matches existing files with `±1 day` tolerance, preserves existing dates when re-downloading/repairing an existing period, and clamps a newly downloaded period's start date to `prev_end` when `prev_end == ui_start + 1 day` (verified via the previous `.txt` UTC timestamp) so timelines remain seamless.
4. **Safety & validation**:
   - Aborts immediately (exit code `42`) on `/ap/signin`, MFA/2FA, or CAPTCHA.
   - Verifies every downloaded `.txt` starts with `settlement-id\t` and matches the expected end date and payout before saving (preventing duplicate/wrong-period `.txt` corruption).
   - Never closes Chrome or user tabs.

## CLI Usage

Driver: `/home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments/download_amazon_payments.py`

### 1. Read-only scan across all marketplaces and account types

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments/download_amazon_payments.py \
  scan --since 2026-10-25
```

### 2. Download all missing/new reports and repair flagged `.txt`/`.pdf` issues

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments/download_amazon_payments.py \
  download --since 2026-10-25
```

### 3. Target a specific marketplace, account type, or single existing period (`--force`)

```bash
# Re-download a single existing .com Standard Orders period
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments/download_amazon_payments.py \
  download --domains com --account-types PAYABLE --period 2026-11-25 --force

# Sync only .com Invoiced Orders
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments/download_amazon_payments.py \
  download --domains com --account-types INVOICING --since 2026-01-01
```

### 4. Local audit (`.txt`/`.pdf` pairing + `check_amz_payments.py`)

```bash
python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments/download_amazon_payments.py \
  audit
```

### Useful CLI Flags

- `--output-dir PATH`: Override default `/home/cedric/Dropbox/freelancers/projects/bookkeeping/compta/amazon-payments`.
- `--domains com,ca,fr,de,...`: Restrict to specific marketplace domains.
- `--region all|na|eu|jp`: Restrict to a Seller Central region (default `all`).
- `--account-types PAYABLE,INVOICING`: Restrict to specific Account Type values (default: all available in the dropdown).
- `--since YYYY-MM-DD` / `--until YYYY-MM-DD`: Filter closed settlements by end date (default `--since` = 90 days ago).
- `--period YYYY-MM-DD`: Target a single settlement period by end date (`±1 day`).
- `--force`: Re-download and overwrite even if local `.txt` and `.pdf` already exist.
- `--no-fix-issues`: Only download missing files; do not auto-repair existing corrupt `.txt` or mismatched `.pdf` filenames.
- `--dry-run`: Preview actions without writing files.
- `--txt-only` / `--pdf-only`: Download only one artifact type.
- `--skip-audit`: Skip the automatic post-download audit.

See [NOTES.md](file:///home/cedric/Applications/AmazonTemplate3/ai-skills/bookkeeping-reports/amazon-payments/NOTES.md) for verified live DOM selectors, locale/currency parsing rules, `check_amz_payments.py` stream-heuristic notes, and dated audit logs.
