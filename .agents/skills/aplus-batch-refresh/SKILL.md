---
name: aplus-batch-refresh
description: >-
  Recursively regenerate and re-upload Amazon A+ content across product folders in
  the AmazonTemplate3 sizing directory with strict per-product isolation, conservative
  SP-API pacing, instant throttle/block auto-pause, crash-safe resume, and FAQ/partial-ASIN
  recovery. Use when asked to batch-refresh or recursively update A+ content or size charts.
---

# Batch / Recursive A+ Content Refresh

Use the headless C++ CLI tool `aplus-women-shoes-refresh` (backed by `APlusBatchRefresher` in `AmazonTemplate3Lib/aplus/APlusBatchRefresher.{h,cpp}` and `AmazonAplusApi` throttle telemetry) whenever you need to recursively regenerate size charts and/or re-upload A+ content across `{workingDir}/sizing/*`.

## Core Safety Invariants (Never Violate)

1. **Never drive stateful `PaneSizing` GUI in a loop.** Always run the headless per-product engine (`APlusBatchRefresher`) so each folder is loaded into an isolated context and destroyed before moving on.
2. **Never upload to parent ASINs.** Folders named `P-...` are named after the parent *seller SKU*; always associate only real child ASINs (`parentAsin` must never appear in `childAsins`).
3. **Never mix files across products or colors.** Every image/FAQ path is verified to resolve canonically inside `<productDir>/aplus/`, and each color is explicitly bound to `{colorName, childAsins, images}`.
4. **Always run a 1-product canary first** (`plan --limit-folders 1` → visually inspect regenerated chart PNGs → `upload --limit-products 1`) and let the user verify in Seller Central before running the full catalog.
5. **Conservative pacing + instant auto-pause:**
   - Default safe pacing: `--call-delay-ms 2500 --doc-cooldown-ms 10000 --product-cooldown-ms 25000`.
   - Any HTTP `429`, `503`/`502`/`504`, `QuotaExceeded`, unexpected `403` (`Access to requested resource is denied`), `401`, or 3 consecutive network errors triggers an immediate pause (exit code `75`) and atomically flushes `{workingDir}/sizing/aplus_refresh_journal.json`.
   - Manual pause at any time: `touch {workingDir}/sizing/PAUSE`.

## Standard Runbook

### 1. Build & Test
```bash
cmake --build build-release --target aplus-women-shoes-refresh APlusBatchRefresherTests -j$(nproc)
QT_QPA_PLATFORM=offscreen ctest --test-dir build-release -R APlusBatchRefresherTests --output-on-failure
```

### 2. Scan (Read-Only)
```bash
QT_QPA_PLATFORM=offscreen ./build-release/AmazonTemplate3/aplus-women-shoes-refresh scan
```

### 3. Plan (Catalog Verification + Local Regeneration, Zero Amazon Writes)
- Verifies per-marketplace child-ASIN existence, detects narrow vs. regular widths, backs up `aplus/index.json` to `index.json.pre-delta.bak`, regenerates size charts, and checkpoints after every folder:
```bash
# Canary (1 folder)
QT_QPA_PLATFORM=offscreen ./build-release/AmazonTemplate3/aplus-women-shoes-refresh plan --limit-folders 1

# Full catalog (resumable if interrupted)
QT_QPA_PLATFORM=offscreen ./build-release/AmazonTemplate3/aplus-women-shoes-refresh plan --catalog-delay-ms 1500 \
  2>&1 | tee {workingDir}/sizing/aplus_refresh_plan.log
```

### 4. Upload (Paced & Crash-Resumable)
```bash
# Canary
QT_QPA_PLATFORM=offscreen ./build-release/AmazonTemplate3/aplus-women-shoes-refresh upload --limit-products 1

# Full catalog / Resume after crash or pause
rm -f {workingDir}/sizing/PAUSE && \
QT_QPA_PLATFORM=offscreen ./build-release/AmazonTemplate3/aplus-women-shoes-refresh upload \
  --call-delay-ms 2500 --doc-cooldown-ms 10000 --product-cooldown-ms 25000 \
  2>&1 | tee -a {workingDir}/sizing/aplus_refresh_upload.log
```

### 5. Status & Recovery Helpers (`ai-scripts/aplus/journal_helpers.py`)
```bash
# Check overall counts
QT_QPA_PLATFORM=offscreen ./build-release/AmazonTemplate3/aplus-women-shoes-refresh status

# Inspect skipped_not_in_catalog (distinguish truly unlisted vs. partial valid child ASINs)
python3 ai-scripts/aplus/journal_helpers.py inspect-skipped

# Strip missing child ASINs from partial units and requeue as pending
python3 ai-scripts/aplus/journal_helpers.py requeue-partial --dry-run
python3 ai-scripts/aplus/journal_helpers.py requeue-partial

# Inspect FAQ keyword rejections (e.g. glans on NL/SE, szmat in szmatką on PL, esclusivo on IT)
python3 ai-scripts/aplus/journal_helpers.py inspect-faq-failures
```

## Adapting for Future Batch A+ Updates
- Update the category/cutoff filter in `APlusBatchRefresher::scanEligibleFolders()` and regeneration step in `APlusBatchRefresher::runPlan()` if refreshing another category (e.g., men's shoes, clothing, or FAQ/image updates) rather than women's shoes.
- Always consult `.codex/memory/project_aplus_api_lessons.md` before changing SP-API A+ payload construction.
