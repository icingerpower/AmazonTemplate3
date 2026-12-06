---
name: update-bullet-points
description: >-
  Update product bullet points for a SKU family across Amazon SP-API Listings Items,
  the local bulletPoints.ini AI cache, and filled Excel templates (*FILLEDNEW*.xlsm/.xlsx)
  using ai-scripts/bullet-points/update_bullet_points.py.
---

# Update Bullet Points Across SP-API, Cache & Templates

Use `ai-scripts/bullet-points/update_bullet_points.py` (with `ai-scripts/spapi_auth.py` for D-Bus Secret Service LWA credentials — never store or print secrets).

## Procedure

1. Create or update a JSON job file under `ai-scripts/bullet-points/jobs/<job>.json`.
2. Dry-run first:
   ```bash
   python3 ai-scripts/bullet-points/update_bullet_points.py --job ai-scripts/bullet-points/jobs/<job>.json --dry-run
   ```
3. Canary on representative marketplaces (`FR,BE,US,JP`) before running all SKUs:
   ```bash
   python3 ai-scripts/bullet-points/update_bullet_points.py --job ai-scripts/bullet-points/jobs/<job>.json --spapi --canary FR,BE,US,JP
   ```
4. Run full SP-API PATCH, then update `bulletPoints.ini` cache + Excel templates, then verify:
   ```bash
   python3 ai-scripts/bullet-points/update_bullet_points.py --job ai-scripts/bullet-points/jobs/<job>.json --spapi
   python3 ai-scripts/bullet-points/update_bullet_points.py --job ai-scripts/bullet-points/jobs/<job>.json --cache --templates
   python3 ai-scripts/bullet-points/update_bullet_points.py --job ai-scripts/bullet-points/jobs/<job>.json --verify
   ```

See `ai-scripts/README.md` for full details on JP seller ID resolution, `language_tag` probing, and surgical OOXML patching.
