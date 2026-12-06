# AI Operational Scripts (`ai-scripts/`)

These scripts are **not part of the C++ Qt application** and are intended to be
invoked exceptionally by an AI assistant (or manually during one-off operations)
without modifying `AmazonTemplate3/` or `AmazonTemplate3Lib/`.

## Credential Resolution (`spapi_auth.py`)

`spapi_auth.py` mirrors `AmazonTemplate3/SettingsTable.cpp` and
`../common/secrets/SecretStore.cpp`:

- **Sensitive credentials** (`AmazonApi/lwaClientId`, `AmazonApi/lwaClientSecret`,
  `AmazonApi/{eu,na,jp}/lwaRefreshToken`) are fetched directly at runtime from
  the desktop Secret Service over D-Bus (`org.freedesktop.secrets`, attributes
  `application=AmazonTemplate3`, `account=<key>`).
- **Non-sensitive Seller IDs** (`AmazonApi/{eu,na,jp}/sellerId`) are read from
  `~/Dropbox/freelancers/projects/workingDirectory/amazonTemplate3/settings.ini`.
- **No secrets are stored in this directory or printed to stdout/stderr.**
- **LWA only (no SigV4)**: SP-API calls use only the `x-amz-access-token` header.
- **JP Seller ID caveat**: If `settings.ini` holds a stale JP `sellerId` and
  Amazon returns HTTP 400 `Invalid 'accountId' provided`, `spapi_auth.py`
  auto-resolves the active JP seller ID via `/sellers/v1/account`.

## Updating Bullet Points (`bullet-points/update_bullet_points.py`)

Drives a three-part update from a JSON job file under `ai-scripts/bullet-points/jobs/`
(see also workspace skill `.agents/skills/update-bullet-points/SKILL.md`):

1. **SP-API Listings Items PATCH (`--spapi`)**:
   - Probes each marketplace (`UK, DE, FR, ES, IT, NL, SE, PL, BE, IE, TR, US, CA, MX, JP`)
     to read the listing's live `productType` (e.g. `BOOT`) and `language_tag`
     (e.g. `nl_BE` on BE, `fr_FR` on FR, `ja_JP` on JP).
   - Sends `PATCH /listings/2021-08-01/items/{sellerId}/{sku}?marketplaceIds={mpId}`
     replacing `/attributes/bullet_point` with the 5 translated bullets for the
     parent SKU and every child size SKU.
   - Always test with `--dry-run` and `--canary FR,BE,US,JP` before running all SKUs.
   - Checks Amazon's response body for `"status": "INVALID"` (since HTTP 200 can
     still carry validation failures).

2. **AI Cache (`--cache`)**:
   - Updates `bulletPoints.ini` inside `job.template_dir` using exact
     `QSettings::IniFormat` UTF-8 JSON-string serialization for both child
     (`..._{parentSku}_{variation}_bullet_point%23%251.value`) and parent
     (`..._{parentSku}__bullet_point%23%251.value`) keys across all 10 languages.

3. **Excel Templates (`--templates`)**:
   - Updates every `*FILLEDNEW*.xlsm` / `*.xlsx` file (excluding processing
     summaries and backup copies) in `job.template_dir`.
   - Uses **surgical OOXML patching** (appends new `<si>` strings to
     `xl/sharedStrings.xml` and updates only the target `<c><v>` indices in the
     template worksheet XML). This avoids `openpyxl` re-serialization, preserving
     images, drawings, styles, formulas, data validations, and VBA macros intact.

4. **Verification (`--verify`)**:
   - Independently verifies `bulletPoints.ini`, every Excel workbook (via
     `openpyxl`), and live SP-API read-backs.

## Example Commands

```bash
# 1. Dry-run everything
python3 ai-scripts/bullet-points/update_bullet_points.py \
  --job ai-scripts/bullet-points/jobs/cjns2657798_white_velvet_lighting.json --dry-run

# 2. Canary SP-API PATCH (parent + first child on 4 representative regions/markets)
python3 ai-scripts/bullet-points/update_bullet_points.py \
  --job ai-scripts/bullet-points/jobs/cjns2657798_white_velvet_lighting.json \
  --spapi --canary FR,BE,US,JP

# 3. Full SP-API PATCH across all live marketplaces and sizes
python3 ai-scripts/bullet-points/update_bullet_points.py \
  --job ai-scripts/bullet-points/jobs/cjns2657798_white_velvet_lighting.json --spapi

# 4. Update bulletPoints.ini + all FILLEDNEW Excel templates
python3 ai-scripts/bullet-points/update_bullet_points.py \
  --job ai-scripts/bullet-points/jobs/cjns2657798_white_velvet_lighting.json \
  --cache --templates

# 5. End-to-end verification
python3 ai-scripts/bullet-points/update_bullet_points.py \
  --job ai-scripts/bullet-points/jobs/cjns2657798_white_velvet_lighting.json --verify
```

## Batch / Recursive A+ Refresh (`aplus/journal_helpers.py`)

Companion utilities for the C++ headless CLI `aplus-women-shoes-refresh`
(see workspace skill `.agents/skills/aplus-batch-refresh/SKILL.md`):

```bash
# Classify skipped_not_in_catalog units into ALL_MISSING vs PARTIAL_VALID
python3 ai-scripts/aplus/journal_helpers.py inspect-skipped

# Strip missing child ASINs from partial units and requeue as pending
python3 ai-scripts/aplus/journal_helpers.py requeue-partial --dry-run
python3 ai-scripts/aplus/journal_helpers.py requeue-partial

# Inspect failed_content FAQ keyword rejections
python3 ai-scripts/aplus/journal_helpers.py inspect-faq-failures
```
