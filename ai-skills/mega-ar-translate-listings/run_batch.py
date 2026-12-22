#!/usr/bin/env python3
"""
Crash-safe, resumable batch orchestrator for publishing qualifying EU/US product
families onto Amazon UAE (AE) and Amazon Saudi Arabia (SA) via Full SP-API.

Per-family isolated pipeline:
  1. Skip if already marked DONE in batch_progress.json or already live in existing_mena_catalog.json
  2. extract_family.py     -> source_family.json
  3. translate_mena.py     -> translations_mena.json + preview_translations.md (gpt-5.2, cached)
  4. build_mena_payload.py -> spapi_payload_{AE,SA}.json (en_AE on AE, ar_AE on SA, FBA AMAZON_EU)
  5. Optional zero-write VALIDATION_PREVIEW gate (skipped when --skip-preview is set, since
     --upload already runs the exact same 4-round closed-loop auto-repair)
  6. Direct PUT upload with closed-loop repair (optionally parallel across AE & SA via --parallel-markets,
     which use separate Seller IDs & separate SP-API rate-limit buckets)
  7. Optional 1-ahead pipelined --prefetch overlaps extract+translate+build for family N+1 while
     family N is uploading to AE/SA
  8. Checkpoint batch_progress.json + batch_journal.jsonl after every family (main thread only)
  9. Auto-pause after --max-consecutive-failures to prevent cascading errors/throttling
"""

from __future__ import annotations

import argparse
from concurrent.futures import Future, ThreadPoolExecutor
import json
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Set, Tuple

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
    psku = (model.get("parent_sku") or "").strip()
    seed = (model.get("seed_sku") or "").strip()
    mid = (model.get("model_id") or "").strip()
    if psku and psku in live_skus:
        return True
    if seed and seed in live_skus:
        return True
    for s in (model.get("sample_skus") or []):
        if s and s in live_skus:
            return True
    # Only use prefix substring fallback for legacy CJ-grouped entries (no explicit parent_sku)
    if not psku and mid and len(mid) >= 8 and any(mid in s for s in live_skus):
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


def prepare_family(
    model: Dict[str, Any],
    target_markets: List[str],
) -> Dict[str, Any]:
    """Steps 1-3: Extract live EU/US family, translate via OpenAI (cached), and compile AE/SA payloads."""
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
        cp = _run_step(
            [sys.executable, str(SKILL_DIR / "extract_family.py"), "--sku", seed_sku, "--out-dir", str(fdir)],
            timeout_s=600,
        )
        result["steps"]["extract"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-500:]}
        if cp.returncode != 0 or not src_file.exists():
            result["status"] = "EXTRACT_FAILED"
            return result
    else:
        result["steps"]["extract"] = {"rc": 0, "cached": True}

    src = json.loads(src_file.read_text(encoding="utf-8"))
    result["parent_sku"] = (src.get("parent") or {}).get("sku", "")
    result["child_count"] = len(src.get("children") or [])
    result["family_skus"] = [
        s for s in ([result["parent_sku"]] + [c.get("sku", "") for c in (src.get("children") or [])]) if s
    ]
    result["product_type"] = (src.get("parent") or (src.get("children") or [{}])[0]).get("product_type", "")

    # Step 2: Translate (gpt-5.2, cached)
    tr_file = fdir / "translations_mena.json"
    if not tr_file.exists():
        cp = _run_step(
            [sys.executable, str(SKILL_DIR / "translate_mena.py"), "--family-dir", str(fdir)],
            timeout_s=900,
        )
        result["steps"]["translate"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-500:]}
        if cp.returncode != 0 or not tr_file.exists():
            result["status"] = "TRANSLATE_FAILED"
            return result
    else:
        result["steps"]["translate"] = {"rc": 0, "cached": True}

    # Step 3: Build schema-driven AE/SA payloads
    cp = _run_step(
        [sys.executable, str(SKILL_DIR / "build_mena_payload.py"), "--family-dir", str(fdir), "--markets", m_arg],
        timeout_s=180,
    )
    result["steps"]["build"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-400:]}
    if cp.returncode != 0:
        result["status"] = "BUILD_FAILED"
        return result

    result["status"] = "PREPARED"
    return result


def publish_prepared_family(
    result: Dict[str, Any],
    target_markets: List[str],
    dry_run: bool,
    skip_preview: bool,
    parallel_markets: bool,
    pace_s: float,
) -> Dict[str, Any]:
    """Steps 4-5: Optional VALIDATION_PREVIEW + Direct PUT upload (optionally parallel AE & SA)."""
    if result.get("status") != "PREPARED":
        return result
    fdir = Path(result["dir"])
    m_arg = ",".join(target_markets)

    # Step 4: Optional zero-write VALIDATION_PREVIEW gate
    if dry_run or not skip_preview:
        cp = _run_step(
            [sys.executable, str(SKILL_DIR / "upload_and_verify.py"), "--family-dir", str(fdir), "--markets", m_arg, "--preview"],
            timeout_s=1200,
        )
        result["steps"]["preview"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-800:]}
        if cp.returncode != 0:
            result["status"] = "PREVIEW_FAILED"
            return result

    if dry_run:
        result["status"] = "DRY_RUN_VALID"
        return result

    # Step 5: Direct PUT upload with closed-loop repair (parallel AE & SA when --parallel-markets)
    if parallel_markets and len(target_markets) > 1:
        def _upload_one(mp: str) -> Tuple[str, subprocess.CompletedProcess]:
            return mp, _run_step(
                [sys.executable, str(SKILL_DIR / "upload_and_verify.py"), "--family-dir", str(fdir), "--markets", mp, "--upload"],
                timeout_s=1800,
            )

        with ThreadPoolExecutor(max_workers=len(target_markets)) as pool:
            futs = [pool.submit(_upload_one, mp) for mp in target_markets]
            failed_mps = []
            for fut in futs:
                mp, cp = fut.result()
                result["steps"][f"upload_{mp}"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-700:]}
                if cp.returncode != 0:
                    failed_mps.append(mp)
        if failed_mps:
            result["status"] = "UPLOAD_PARTIAL"
            return result
    else:
        cp = _run_step(
            [sys.executable, str(SKILL_DIR / "upload_and_verify.py"), "--family-dir", str(fdir), "--markets", m_arg, "--upload"],
            timeout_s=1800,
        )
        result["steps"]["upload"] = {"rc": cp.returncode, "tail": (cp.stdout + cp.stderr)[-800:]}
        if cp.returncode != 0:
            result["status"] = "UPLOAD_PARTIAL"
            return result

    if pace_s > 0:
        time.sleep(pace_s)
    result["status"] = "DONE"
    return result


def process_family(
    model: Dict[str, Any],
    target_markets: List[str],
    dry_run: bool,
    pace_s: float,
    skip_preview: bool = False,
    parallel_markets: bool = False,
) -> Dict[str, Any]:
    prep = prepare_family(model, target_markets)
    return publish_prepared_family(
        prep,
        target_markets=target_markets,
        dry_run=dry_run,
        skip_preview=skip_preview,
        parallel_markets=parallel_markets,
        pace_s=pace_s,
    )


def main() -> int:
    ap = argparse.ArgumentParser(description="Crash-safe resumable batch publisher for Amazon.ae and Amazon.sa.")
    ap.add_argument("--manifest", default=str(DEFAULT_MANIFEST))
    ap.add_argument("--existing", default=str(DEFAULT_EXISTING))
    ap.add_argument("--bucket", default="ALL", help="ALL or comma-separated buckets (BURKINI,MUSLIM_WOMEN_DRESS,MUSLIM_MEN_DRESS,SHOES_HEELS_BOOTS)")
    ap.add_argument("--markets", default="AE,SA")
    ap.add_argument("--limit", type=int, default=10, help="Max families to process this run (0 = all remaining)")
    ap.add_argument("--dry-run", action="store_true", help="Stop after VALIDATION_PREVIEW without uploading")
    ap.add_argument("--retry-failed", action="store_true", help="Retry families previously marked *_FAILED or UPLOAD_PARTIAL")
    ap.add_argument("--skip-preview", action="store_true", help="Skip separate VALIDATION_PREVIEW pass (--upload still runs closed-loop repair)")
    ap.add_argument("--parallel-markets", action="store_true", help="Upload AE and SA concurrently (separate Seller IDs & rate limits)")
    ap.add_argument("--prefetch", action="store_true", help="Overlap extract+translate+build for next family while current family uploads")
    ap.add_argument("--max-consecutive-failures", type=int, default=5)
    ap.add_argument("--pace-seconds", type=float, default=1.0)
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

    print(
        f"=== MENA Batch Runner | manifest={Path(args.manifest).name} | candidates={len(candidates)} "
        f"| markets={markets} | limit={args.limit or 'ALL'} | skip_preview={args.skip_preview} "
        f"| parallel_markets={args.parallel_markets} | prefetch={args.prefetch} ===",
        flush=True,
    )

    # Pre-filter initial runnable queue (re-checked before upload to catch intra-run sibling dedup!)
    def _next_runnable_idx(start_idx: int) -> Optional[Tuple[int, List[str]]]:
        nonlocal skipped
        i = start_idx
        while i < len(candidates):
            m = candidates[i]
            mid = m["model_id"]
            prev = prog["families"].get(mid) or {}
            st_prev = prev.get("status", "")
            if st_prev in ("DONE", "SKIPPED_EXISTING"):
                skipped += 1
                i += 1
                continue
            if (st_prev.endswith("FAILED") or st_prev == "UPLOAD_PARTIAL") and not args.retry_failed:
                skipped += 1
                i += 1
                continue
            needed = [mp for mp in markets if not _model_already_live(m, existing.get(mp, set()))]
            if not needed:
                prog["families"][mid] = {"status": "SKIPPED_EXISTING", "bucket": m["bucket"], "ts_utc": _now_utc()}
                _save_progress(prog)
                skipped += 1
                i += 1
                continue
            return i, needed
        return None

    prefetch_pool = ThreadPoolExecutor(max_workers=1) if args.prefetch else None
    prefetched: Optional[Tuple[int, List[str], Future]] = None

    try:
        idx = 0
        while True:
            if args.limit > 0 and processed >= args.limit:
                break

            # Claim next item (either already prefetched or freshly found)
            if prefetched is not None:
                cur_idx, needed_mps, prep_fut = prefetched
                prefetched = None
                idx = cur_idx + 1
            else:
                nxt = _next_runnable_idx(idx)
                if nxt is None:
                    break
                cur_idx, needed_mps = nxt
                idx = cur_idx + 1
                prep_fut = None

            m = candidates[cur_idx]
            mid = m["model_id"]

            # Re-verify intra-run dedup (in case previous family uploaded the same parent SKU!)
            needed_mps = [mp for mp in needed_mps if not _model_already_live(m, existing.get(mp, set()))]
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

            # Wait for prep (or run prep now)
            try:
                if prep_fut is not None:
                    prep_res = prep_fut.result()
                else:
                    prep_res = prepare_family(m, needed_mps)
            except Exception as exc:
                prep_res = {"model_id": mid, "bucket": m["bucket"], "status": "EXCEPTION", "error": str(exc)}

            # Kick off 1-ahead prefetch for the NEXT runnable family while THIS family uploads to AE & SA!
            if prefetch_pool is not None and (args.limit == 0 or processed < args.limit):
                nxt_pre = _next_runnable_idx(idx)
                if nxt_pre is not None:
                    n_idx, n_mps = nxt_pre
                    n_model = candidates[n_idx]
                    # Avoid prefetching a duplicate parent SKU if we already know current parent SKU
                    cur_psku = prep_res.get("parent_sku", "")
                    if not (cur_psku and cur_psku == n_model.get("parent_sku")):
                        prefetched = (n_idx, n_mps, prefetch_pool.submit(prepare_family, n_model, n_mps))
                        idx = n_idx + 1

            # Upload THIS family (in parallel across AE + SA if --parallel-markets)
            try:
                res = publish_prepared_family(
                    prep_res,
                    target_markets=needed_mps,
                    dry_run=args.dry_run,
                    skip_preview=args.skip_preview,
                    parallel_markets=args.parallel_markets,
                    pace_s=args.pace_seconds,
                )
            except Exception as exc:
                res = {"model_id": mid, "bucket": m["bucket"], "status": "EXCEPTION", "error": str(exc)}

            elapsed = round(time.time() - t0, 1)
            res["elapsed_s"] = elapsed
            res["ts_utc"] = _now_utc()

            prog["families"][mid] = {
                "status": res["status"],
                "bucket": m["bucket"],
                "product_type": res.get("product_type", ""),
                "parent_sku": res.get("parent_sku", ""),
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

            print(
                f"  => {res['status']} ({res.get('product_type', '?')}, {res.get('child_count', '?')} children, {elapsed}s)",
                flush=True,
            )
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
    finally:
        if prefetch_pool is not None:
            prefetch_pool.shutdown(wait=False)

    print(
        f"\n=== Batch Summary: processed={processed}, succeeded={succeeded}, failed={failed}, skipped={skipped} ===",
        flush=True,
    )
    return 0 if failed == 0 else 2


if __name__ == "__main__":
    sys.exit(main())
