#!/usr/bin/env python3
"""
Crash-safe, resumable batch orchestrator for publishing qualifying EU/US product
families onto Amazon UAE (AE) and Amazon Saudi Arabia (SA) via Full SP-API.

Per-family isolated pipeline:
  1. Skip if already marked DONE in batch_progress.json or already live in existing_mena_catalog.json
  2. extract_family.py   -> source_family.json
  3. translate_mena.py   -> translations_mena.json + preview_translations.md (gpt-5.2, cached)
  4. build_mena_payload.py -> spapi_payload_{AE,SA}.json (en_AE on AE, ar_AE on SA, FBA AMAZON_EU)
  5. upload_and_verify.py --preview (zero-write gate)
  6. upload_and_verify.py --upload  (direct PUT with closed-loop repair)
  7. Checkpoint batch_progress.json + batch_journal.jsonl after every family
  8. Auto-pause after --max-consecutive-failures to prevent cascading errors/throttling
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Set

SKILL_DIR = Path(__file__).resolve().parent
WORK_ROOT = Path("/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai")
DEFAULT_MANIFEST = WORK_ROOT / "mena_manifest_with_local_csv.json"
DEFAULT_EXISTING = WORK_ROOT / "existing_mena_catalog.json"
PROGRESS_FILE = WORK_ROOT / "batch_progress.json"
JOURNAL_FILE = WORK_ROOT / "batch_journal.jsonl"


def _now_utc() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _append_journal(event: Dict[str, Any]) -> None:
    rec = dict(event)
    rec["ts_utc"] = _now_utc()
    with JOURNAL_FILE.open("a", encoding="utf-8") as f:
        f.write(json.dumps(rec, ensure_ascii=False) + "\n")


def _load_progress() -> Dict[str, Any]:
    if PROGRESS_FILE.exists():
        try:
            return json.loads(PROGRESS_FILE.read_text(encoding="utf-8"))
        except Exception:
            pass
    return {"updated_utc": "", "families": {}, "uploaded_skus": {"AE": [], "SA": []}}


def _save_progress(prog: Dict[str, Any]) -> None:
    prog["updated_utc"] = _now_utc()
    tmp = PROGRESS_FILE.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(prog, ensure_ascii=False, indent=2), encoding="utf-8")
    tmp.replace(PROGRESS_FILE)


def _load_existing_skus(path: Path) -> Dict[str, Set[str]]:
    if not path.exists():
        return {"AE": set(), "SA": set()}
    data = json.loads(path.read_text(encoding="utf-8"))
    return {
        "AE": set(data.get("AE", {}).get("skus") or []),
        "SA": set(data.get("SA", {}).get("skus") or []),
    }


def _model_already_live(model: Dict[str, Any], live_skus: Set[str]) -> bool:
    seed = (model.get("seed_sku") or "").strip()
    mid = (model.get("model_id") or "").strip()
    if seed and seed in live_skus:
        return True
    if mid and len(mid) >= 8 and any(mid in s for s in live_skus):
        return True
    return False


def _run_step(cmd: List[str], timeout_s: int = 360) -> subprocess.CompletedProcess:
    return subprocess.run(
        cmd,
        capture_output=True,
        text=True,
        timeout=timeout_s,
    )


def _safe_slug(text: str) -> str:
    return "".join(c if c.isalnum() or c in "-_" else "_" for c in text)[:60]


def process_family(
    model: Dict[str, Any],
    target_markets: List[str],
    dry_run: bool,
    pace_s: float,
) -> Dict[str, Any]:
    mid = model["model_id"]
    bucket = model["bucket"]
    seed_sku = model["seed_sku"]
    fdir = WORK_ROOT / f"batch-{bucket.lower()}-{_safe_slug(mid)}"
    fdir.mkdir(parents=True, exist_ok=True)
    m_arg = ",".join(target_markets)

    result: Dict[str, Any] = {
        "model_id": mid,
        "bucket": bucket,
        "seed_sku": seed_sku,
        "markets": target_markets,
        "dir": str(fdir),
        "status": "STARTED",
        "steps": {},
    }

    # Step 1: Extract live EU/UK/US family
    src_file = fdir / "source_family.json"
    if not src_file.exists():
        cp = _run_step([sys.executable, str(SKILL_DIR / "extract_family.py"), "--sku", seed_sku, "--out-dir", str(fdir)], timeout_s=240)
        result["steps"]["extract"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-500:]}
        if cp.returncode != 0 or not src_file.exists():
            result["status"] = "EXTRACT_FAILED"
            return result
    else:
        result["steps"]["extract"] = {"rc": 0, "cached": True}

    src = json.loads(src_file.read_text(encoding="utf-8"))
    result["parent_sku"] = (src.get("parent") or {}).get("sku", "")
    result["child_count"] = len(src.get("children") or [])
    result["family_skus"] = [s for s in ([result["parent_sku"]] + [c.get("sku", "") for c in (src.get("children") or [])]) if s]
    result["product_type"] = (src.get("parent") or (src.get("children") or [{}])[0]).get("product_type", "")

    # Step 2: Translate (gpt-5.2, cached)
    tr_file = fdir / "translations_mena.json"
    if not tr_file.exists():
        cp = _run_step([sys.executable, str(SKILL_DIR / "translate_mena.py"), "--family-dir", str(fdir)], timeout_s=480)
        result["steps"]["translate"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-500:]}
        if cp.returncode != 0 or not tr_file.exists():
            result["status"] = "TRANSLATE_FAILED"
            return result
    else:
        result["steps"]["translate"] = {"rc": 0, "cached": True}

    # Step 3: Build schema-driven AE/SA payloads
    cp = _run_step([sys.executable, str(SKILL_DIR / "build_mena_payload.py"), "--family-dir", str(fdir), "--markets", m_arg], timeout_s=120)
    result["steps"]["build"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-400:]}
    if cp.returncode != 0:
        result["status"] = "BUILD_FAILED"
        return result

    # Step 4: Zero-write VALIDATION_PREVIEW gate
    cp = _run_step([sys.executable, str(SKILL_DIR / "upload_and_verify.py"), "--family-dir", str(fdir), "--markets", m_arg, "--preview"], timeout_s=360)
    result["steps"]["preview"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-800:]}
    if cp.returncode != 0:
        result["status"] = "PREVIEW_FAILED"
        return result

    if dry_run:
        result["status"] = "DRY_RUN_VALID"
        return result

    # Step 5: Direct PUT upload with closed-loop repair
    cp = _run_step([sys.executable, str(SKILL_DIR / "upload_and_verify.py"), "--family-dir", str(fdir), "--markets", m_arg, "--upload"], timeout_s=600)
    result["steps"]["upload"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-800:]}
    if cp.returncode != 0:
        result["status"] = "UPLOAD_PARTIAL"
        return result

    if pace_s > 0:
        time.sleep(pace_s)
    result["status"] = "DONE"
    return result


def main() -> int:
    ap = argparse.ArgumentParser(description="Crash-safe resumable batch publisher for Amazon.ae and Amazon.sa.")
    ap.add_argument("--manifest", default=str(DEFAULT_MANIFEST))
    ap.add_argument("--existing", default=str(DEFAULT_EXISTING))
    ap.add_argument("--bucket", default="ALL", help="ALL or comma-separated buckets (BURKINI,MUSLIM_WOMEN_DRESS,MUSLIM_MEN_DRESS,SHOES_HEELS_BOOTS)")
    ap.add_argument("--markets", default="AE,SA")
    ap.add_argument("--limit", type=int, default=10, help="Max families to process this run (0 = all remaining)")
    ap.add_argument("--dry-run", action="store_true", help="Stop after VALIDATION_PREVIEW without uploading")
    ap.add_argument("--retry-failed", action="store_true", help="Retry families previously marked *_FAILED")
    ap.add_argument("--max-consecutive-failures", type=int, default=3)
    ap.add_argument("--pace-seconds", type=float, default=2.0)
    args = ap.parse_args()

    manifest = json.loads(Path(args.manifest).read_text(encoding="utf-8"))
    existing = _load_existing_skus(Path(args.existing))
    prog = _load_progress()
    prog.setdefault("uploaded_skus", {"AE": [], "SA": []})
    for mp_k in ("AE", "SA"):
        existing[mp_k].update(prog["uploaded_skus"].get(mp_k) or [])

    markets = [m.strip().upper() for m in args.markets.split(",") if m.strip()]
    buckets = {b.strip().upper() for b in args.bucket.split(",") if b.strip()}
    kept = manifest.get("kept") or []

    # Filter & prioritize by 12m sales descending so bestsellers publish first!
    candidates = [
        m for m in kept
        if ("ALL" in buckets or m["bucket"].upper() in buckets)
    ]
    candidates.sort(key=lambda m: (-int(m.get("sales_12m", 0)), -int(m.get("sales_3y", 0)), m.get("model_id", "")))

    processed = 0
    succeeded = 0
    failed = 0
    skipped = 0
    consec_fail = 0

    print(f"=== MENA Batch Runner | candidates={len(candidates)} | markets={markets} | limit={args.limit or 'ALL'} | dry_run={args.dry_run} ===", flush=True)

    for m in candidates:
        if args.limit > 0 and processed >= args.limit:
            break
        mid = m["model_id"]
        prev = prog["families"].get(mid) or {}
        if prev.get("status") == "DONE":
            skipped += 1
            continue
        if prev.get("status", "").endswith("FAILED") and not args.retry_failed:
            skipped += 1
            continue

        # Determine which target marketplaces still need this model
        needed_mps = [mp for mp in markets if not _model_already_live(m, existing.get(mp, set()))]
        if not needed_mps:
            prog["families"][mid] = {"status": "SKIPPED_EXISTING", "bucket": m["bucket"], "ts_utc": _now_utc()}
            _save_progress(prog)
            skipped += 1
            continue

        processed += 1
        print(
            f"\n[{processed}/{args.limit or len(candidates)}] {m['bucket']} | {mid} | seed={m['seed_sku']} "
            f"| sales12m={m.get('sales_12m', 0)} | markets={needed_mps}",
            flush=True,
        )
        t0 = time.time()
        try:
            res = process_family(m, needed_mps, dry_run=args.dry_run, pace_s=args.pace_seconds)
        except Exception as exc:
            res = {"model_id": mid, "bucket": m["bucket"], "status": "EXCEPTION", "error": str(exc)}
        elapsed = round(time.time() - t0, 1)
        res["elapsed_s"] = elapsed
        res["ts_utc"] = _now_utc()

        prog["families"][mid] = {
            "status": res["status"],
            "bucket": m["bucket"],
            "product_type": res.get("product_type", ""),
            "child_count": res.get("child_count", 0),
            "markets": needed_mps,
            "elapsed_s": elapsed,
            "ts_utc": res["ts_utc"],
            "dir": res.get("dir", ""),
        }
        if res["status"] == "DONE":
            fskus = res.get("family_skus") or []
            for mp_k in needed_mps:
                existing[mp_k].update(fskus)
                merged = sorted(set(prog["uploaded_skus"].get(mp_k) or []) | set(fskus))
                prog["uploaded_skus"][mp_k] = merged
        _save_progress(prog)
        _append_journal(res)

        print(f"  => {res['status']} ({res.get('product_type', '?')}, {res.get('child_count', '?')} children, {elapsed}s)", flush=True)
        if res["status"] in ("DONE", "DRY_RUN_VALID"):
            succeeded += 1
            consec_fail = 0
        else:
            failed += 1
            consec_fail += 1
            for sname, sinfo in (res.get("steps") or {}).items():
                if sinfo.get("rc", 0) != 0:
                    print(f"     FAILED STEP [{sname}]: {sinfo.get('tail', '')[-350:]}", flush=True)
            if consec_fail >= args.max_consecutive_failures:
                print(
                    f"\n[AUTO-PAUSE] Reached {consec_fail} consecutive failures. Stopping safely to protect account/quota.",
                    flush=True,
                )
                break

    print(
        f"\n=== Batch Summary: processed={processed}, succeeded={succeeded}, failed={failed}, skipped={skipped} ===",
        flush=True,
    )
    return 0 if failed == 0 else 2


if __name__ == "__main__":
    sys.exit(main())
