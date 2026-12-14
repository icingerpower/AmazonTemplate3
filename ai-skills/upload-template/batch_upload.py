#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Multi-marketplace batch orchestrator for Amazon Seller Central *FILLEDNEW*.xlsm templates.

Decouples slow Seller Central processing into crash-safe resumable phases tracked
in `<folder>/upload_state.json`:
  1. preflight <folder>   — inspect all *FILLEDNEW*.xlsm files, detect duplicate (color, size)
                            variation collisions, check existing summaries, and probe login sessions.
  2. submit    <folder>   — upload pending templates grouped by region (EU -> NA -> JP -> ME),
                            skipping files already recorded or already having a processing summary.
  3. download  <folder>   — visit /listing/status per marketplace, download completed processing
                            summaries, parse error buckets, and write `<folder>/upload_report.md`.
  4. audit     <folder>   — verify Manage Inventory (missing parents, variation child counts,
                            orphaned children, broken thumbnails, and 1-per-color Inactive check).
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Optional, Set

from template_metadata import (
    discover_fillednew_templates,
    parse_template,
    summary_path_for,
)
from processing_summary_parser import parse_processing_summary
from fix_color_collisions import build_collision_fix_plan
from sc_upload_driver import (
    audit_manage_inventory,
    check_or_download_summary,
    daemon_exec,
    upload_template,
)

REGION_ORDER = {"EU": 0, "NA": 1, "JP": 2, "ME": 3}


def extract_suffix(path: Path) -> str:
    """Extract locale/marketplace suffix after FILLEDNEW- (e.g. 'IT', 'en_DE', 'fr_BE')."""
    m = re.search(r"FILLEDNEW-([A-Za-z_]+)", path.stem)
    return m.group(1) if m else path.stem


def load_state(state_file: Path) -> Dict[str, Any]:
    if state_file.exists():
        return json.loads(state_file.read_text(encoding="utf-8"))
    return {}


def save_state(state_file: Path, data: Dict[str, Any]) -> None:
    state_file.write_text(json.dumps(data, ensure_ascii=False, indent=2), encoding="utf-8")


def probe_regional_logins(domains: List[str]) -> Dict[str, Dict[str, Any]]:
    uniq = sorted(set(domains))
    code = f"""
domains = {uniq!r}
probe = ctx.new_page()
out = {{}}
try:
    for dom in domains:
        try:
            probe.goto(f"https://{{dom}}/listing/status", wait_until="domcontentloaded", timeout=25000)
            probe.wait_for_timeout(3000)
            url = probe.url
            logged_in = ("/ap/signin" not in url) and ("/signin" not in url)
            mp = ""
            if logged_in:
                try:
                    mp = probe.locator(".dropdown-account-switcher-header-label-regional").first.inner_text(timeout=3000).strip()
                except Exception:
                    mp = ""
            out[dom] = {{"logged_in": logged_in, "mp": mp, "url": url[:120]}}
        except Exception as ex:
            out[dom] = {{"logged_in": False, "error": str(ex)}}
finally:
    probe.close()
result = out
"""
    return daemon_exec(code, timeout=150.0)


def filter_templates(
    folder: Path,
    only_suffixes: Optional[Set[str]] = None,
    skip_suffixes: Optional[Set[str]] = None,
) -> List[Dict[str, Any]]:
    items: List[Dict[str, Any]] = []
    for fp in discover_fillednew_templates(folder):
        suf = extract_suffix(fp)
        if only_suffixes and suf not in only_suffixes:
            continue
        if skip_suffixes and suf in skip_suffixes:
            continue
        meta = parse_template(fp)
        t = meta.get("target") or {}
        dups = [
            {"parent_sku": f["parent_sku"], "count": len(f["duplicate_color_size"])}
            for f in meta["families"]
            if f["duplicate_color_size"]
        ]
        items.append({
            "path": fp,
            "filename": fp.name,
            "suffix": suf,
            "target": t,
            "rows": meta["total_sku_rows"],
            "families": meta["parent_count"],
            "duplicate_families": dups,
            "has_summary": summary_path_for(fp).exists(),
            "summary_path": summary_path_for(fp),
        })
    items.sort(key=lambda x: (REGION_ORDER.get(x["target"].get("region", "ZZ"), 9), x["target"].get("country_name", ""), x["suffix"]))
    return items


def cmd_preflight(folder: Path, only: Optional[Set[str]], skip: Optional[Set[str]], no_probe: bool) -> int:
    items = filter_templates(folder, only, skip)
    state = load_state(folder / "upload_state.json")
    logins = {}
    if not no_probe:
        domains = [it["target"]["sc_domain"] for it in items if it["target"].get("sc_domain")]
        logins = probe_regional_logins(domains)

    print(f"Found {len(items)} FILLEDNEW template(s) in {folder}\n")
    if logins:
        print("=== Seller Central Login Sessions ===")
        for dom, info in logins.items():
            status = f"OK ({info.get('mp')})" if info.get("logged_in") else f"NOT LOGGED IN ({info.get('error') or info.get('url')})"
            print(f"  {dom:28s}: {status}")
        print()

    print("=== Templates ===")
    dup_total = 0
    for it in items:
        t = it["target"]
        rec = state.get(it["filename"], {})
        st = "SUMMARY_EXISTS" if it["has_summary"] else (f"SUBMITTED:{rec.get('batch_id')}" if rec.get("batch_id") else "PENDING")
        dup_str = f"DUPS={len(it['duplicate_families'])}" if it["duplicate_families"] else "clean"
        if it["duplicate_families"]:
            dup_total += 1
        print(
            f"  {it['suffix']:6s} | {t.get('region','??'):2s} | {t.get('country_name','?'):20s} | "
            f"rows={it['rows']:4d} | {dup_str:7s} | {st:22s} | {it['filename']}"
        )
    if dup_total:
        print(f"\nWARNING: {dup_total} template(s) have duplicate (color, size) collisions that will trigger Amazon 8801 variation exclusions!")
    return 0


def cmd_submit(
    folder: Path,
    only: Optional[Set[str]],
    skip: Optional[Set[str]],
    allow_duplicates: bool,
    force: bool,
) -> int:
    state_file = folder / "upload_state.json"
    state = load_state(state_file)
    items = filter_templates(folder, only, skip)

    # Probe logins first so we don't half-run against logged-out domains
    domains = [it["target"]["sc_domain"] for it in items if it["target"].get("sc_domain")]
    logins = probe_regional_logins(domains)

    for it in items:
        fname = it["filename"]
        t = it["target"]
        if not t:
            print(f"[SKIP] {fname}: unknown marketplace target")
            continue
        if not force and it["has_summary"]:
            print(f"[SKIP] {fname}: processing summary already exists ({it['summary_path'].name})")
            continue
        if not force and state.get(fname, {}).get("batch_id"):
            print(f"[SKIP] {fname}: already submitted (batch_id={state[fname]['batch_id']})")
            continue
        if it["duplicate_families"] and not allow_duplicates:
            print(f"[BLOCKED] {fname}: {len(it['duplicate_families'])} duplicate (color, size) family(ies) — pass --allow-duplicates to upload anyway")
            continue
        dom = t["sc_domain"]
        if not logins.get(dom, {}).get("logged_in"):
            print(f"[SKIP] {fname}: not logged in on {dom}")
            continue

        print(f"[UPLOAD] {fname} -> {t['country_name']} ({dom})...", flush=True)
        for attempt in range(1, 5):
            res = upload_template(it["path"], state_file=state_file)
            if not res.get("throttled"):
                print(f"  -> SUBMITTED batch_id={res.get('batch_id')} ({res.get('status_url')})", flush=True)
                break
            wait_s = 75
            print(
                f"  -> THROTTLED (5 uploads / 5 min limit on {dom}; attempt {attempt}/4): "
                f"waiting {wait_s}s before retrying...",
                flush=True,
            )
            time.sleep(wait_s)
        else:
            raise RuntimeError(f"Still throttled after 4 attempts on {fname}: {res.get('error')}")
    return 0


def cmd_download(folder: Path, only: Optional[Set[str]], skip: Optional[Set[str]], force: bool) -> int:
    state_file = folder / "upload_state.json"
    state = load_state(state_file)
    items = filter_templates(folder, only, skip)
    report_lines = [f"# Upload Processing Summary Report — {folder.name}", ""]

    for it in items:
        fname = it["filename"]
        rec = state.get(fname, {})
        batch_id = rec.get("batch_id")
        sp = it["summary_path"]

        if sp.exists() and not force:
            parsed = parse_processing_summary(sp)
            print(f"[PARSED EXISTING] {sp.name}")
        else:
            if not batch_id and not force:
                print(f"[SKIP] {fname}: no submitted batch_id in upload_state.json")
                continue
            print(f"[CHECK/DOWNLOAD] {fname} (batch_id={batch_id})...", flush=True)
            res = check_or_download_summary(it["path"], batch_id=batch_id, download=True, out_path=sp)
            m = res.get("matched") or {}
            if not res.get("downloaded"):
                print(f"  -> Not ready yet: status={m.get('status')} counts={m.get('counts')}")
                continue
            parsed = res["parsed_summary"]
            rec["summary_downloaded_at"] = datetime.now(timezone.utc).isoformat()
            rec["counts"] = m.get("counts")
            rec["status"] = m.get("status")
            state[fname] = rec
            save_state(state_file, state)
            print(f"  -> DOWNLOADED {sp.name} ({m.get('counts')})")

        b = parsed["buckets"]
        metrics_str = ", ".join(f"{x['label']}: {x['value']}" for x in parsed["metrics"][:5])
        report_lines.append(f"## {it['suffix']} — `{fname}`")
        report_lines.append(f"- **Metrics:** {metrics_str}")
        report_lines.append(
            f"- **Buckets:** image_errors={len(b['image_errors'])}, variation_errors={len(b['variation_errors'])}, "
            f"other_errors={len(b['other_errors'])}, gpsr={len(b['expected_gpsr'])}, "
            f"review_pending={len(b['expected_review_pending'])}, ignored_attr={len(b['expected_ignored_attr'])}"
        )
        for bk in ("variation_errors", "image_errors", "other_errors"):
            for err in b[bk][:10]:
                report_lines.append(f"  - `{bk}` code `{err['code']}` (cnt={err['count']}): {err['message'][:160]}")
        report_lines.append("")

    report_path = folder / "upload_report.md"
    report_path.write_text("\n".join(report_lines), encoding="utf-8")
    print(f"\nWrote consolidated report: {report_path}")
    return 0


def cmd_audit(folder: Path, only: Optional[Set[str]], skip: Optional[Set[str]], expand: bool, check_inactive: bool) -> int:
    items = filter_templates(folder, only, skip)
    out_p = folder / "inventory_audit.json"
    results = json.loads(out_p.read_text(encoding="utf-8")) if out_p.exists() else {}
    for it in items:
        print(f"[AUDIT] {it['suffix']} ({it['target'].get('country_name')})...", flush=True)
        try:
            res = audit_manage_inventory(it["path"], expand_children=expand, check_inactive=check_inactive)
            results[it["suffix"]] = res
            print(
                f"  -> parents={res['found_parents']}/{res['expected_parents']} | "
                f"mismatches={len(res['count_mismatches'])} | orphaned_fams={len(res['orphaned_by_parent'])} | "
                f"bad_parent_imgs={len(res['bad_parent_imgs'])} | bad_child_imgs={len(res['bad_child_imgs'])}",
                flush=True,
            )
        except Exception as ex:
            results[it["suffix"]] = {"error": str(ex)}
            print(f"  -> ERROR: {ex}", flush=True)
        out_p.write_text(json.dumps(results, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"\nSaved Manage Inventory audit JSON: {out_p}")
    return 0


def cmd_diagnose(folder: Path, only: Optional[Set[str]], skip: Optional[Set[str]]) -> int:
    """
    Analyze all *FILLEDNEW*.xlsm templates, downloaded *-processing-summary.xlsm files,
    and inventory_audit.json (if present) to detect catalog/variation/image mistakes
    and generate an actionable `<folder>/remediation_plan.md`.
    """
    items = filter_templates(folder, only, skip)
    collision_plan = build_collision_fix_plan(folder)

    # Aggregate issues across downloaded processing summaries
    var_8801_by_mp: Dict[str, List[str]] = {}
    img_404_urls: Dict[str, Dict[str, Any]] = {}
    img_main_18320: Dict[str, int] = {}
    gtin_101078: Dict[str, int] = {}
    review_100521: Dict[str, int] = {}
    other_err_samples: Dict[str, List[str]] = {}
    summaries_checked: List[str] = []

    for it in items:
        sp = it["summary_path"]
        if not sp.exists():
            continue
        suf = it["suffix"]
        summaries_checked.append(suf)
        parsed = parse_processing_summary(sp)
        b = parsed["buckets"]
        for err in b["variation_errors"]:
            var_8801_by_mp.setdefault(suf, []).append(f"[{err['code']}] {err['message'][:150]}")
        for err in b["image_errors"]:
            if err["code"] == "300404":
                m_url = re.search(r"https?://\S+", err["message"])
                u = m_url.group(0).rstrip(".") if m_url else err["message"][:100]
                rec = img_404_urls.setdefault(u, {"marketplaces": [], "max_skus": 0})
                if suf not in rec["marketplaces"]:
                    rec["marketplaces"].append(suf)
                if err["count"] and err["count"] > rec["max_skus"]:
                    rec["max_skus"] = err["count"]
            elif err["code"] == "18320":
                img_main_18320[suf] = img_main_18320.get(suf, 0) + (err["count"] or 1)
        for err in b["expected_review_pending"]:
            review_100521[suf] = review_100521.get(suf, 0) + (err["count"] or 1)
        for err in b["other_errors"]:
            if err["code"] == "101078":
                gtin_101078[suf] = max(gtin_101078.get(suf, 0), err["count"] or 1)
            else:
                other_err_samples.setdefault(suf, []).append(
                    f"[{err['code']}] (cnt={err['count']}) {err['message'][:140]}"
                )

    lines: List[str] = [
        f"# Upload Diagnostic & Remediation Plan — `{folder.name}`",
        "",
        f"- **Folder:** `{folder}`",
        f"- **Templates scanned:** {len(items)}",
        f"- **Processing summaries analyzed:** {len(summaries_checked)} ({', '.join(summaries_checked) or 'none'})",
        "",
    ]

    # P0: Duplicate (color, size) collisions
    lines.append("## 1. Variation Color+Size Collisions (`8801` — Children Excluded from Parent)")
    if collision_plan["affected_file_count"] > 0:
        lines.append(
            f"- **PRE-FLIGHT DETECTED:** {collision_plan['affected_file_count']} template(s) currently contain "
            f"duplicate `(color#1.value, size)` pairs that will cause Amazon to reject children (`8801`)."
        )
        for f in collision_plan["files"]:
            for d in f["details"]:
                lines.append(
                    f"  - `{f['filename']}` → `{d['parent_sku']}`: `{d['renamed_skus_count']}` SKUs "
                    f"(e.g. `{d['renamed_skus_sample'][0]}`) collide on `{d['colliding_color']!r}` → "
                    f"recommended rename: **`{d['new_color']}`**"
                )
        if collision_plan["ini_updates"]:
            lines.append("- **AI buffer (`filledTexts.ini`) keys to update:**")
            for k, v in collision_plan["ini_updates"].items():
                lines.append(f"  - `{k}` → `{v}`")
        lines.append("- **Suggested action plan:**")
        lines.append(
            f"  1. Preview exact edits: `python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/upload-template/fix_color_collisions.py \"{folder}\"`"
        )
        lines.append(
            f"  2. Apply surgical `.xlsm` + `filledTexts.ini` fixes: `python3 /home/cedric/Applications/AmazonTemplate3/ai-skills/upload-template/fix_color_collisions.py \"{folder}\" --apply`"
        )
        lines.append("  3. Re-upload any already-submitted marketplaces affected by the collision so excluded children re-attach to their parent.")
    else:
        lines.append("- **Templates status:** 0 duplicate `(color, size)` collisions remain in any `*FILLEDNEW*.xlsm` workbook.")
    if var_8801_by_mp:
        lines.append(
            f"- **Historical `8801` in downloaded summaries:** {', '.join(f'{k} ({len(v)} SKUs)' for k, v in sorted(var_8801_by_mp.items()))}"
        )
        if collision_plan["affected_file_count"] == 0:
            lines.append(
                "  - Since the local templates now have 0 collisions, **re-upload** those marketplaces "
                f"(`--only {','.join(sorted(var_8801_by_mp.keys()))} --force`) so the previously excluded children attach to their parent."
            )
    lines.append("")

    # P0/P1: Image Errors
    lines.append("## 2. Image Errors (`18320` Main Image / `300404` HTTP 404)")
    if img_main_18320:
        lines.append("- **CRITICAL — Main image missing/invalid (`18320`):**")
        for mp, cnt in sorted(img_main_18320.items()):
            lines.append(f"  - `{mp}`: {cnt} SKU(s) — check Manage Inventory thumbnails & Fix listing issue drawer for white-background/image violations.")
    else:
        lines.append("- **Main image (`18320`):** None reported in analyzed summaries.")
    if img_404_urls:
        lines.append(f"- **Broken image URLs (`300404` HTTP 404 — {len(img_404_urls)} URL(s)):**")
        for u, rec in sorted(img_404_urls.items()):
            lines.append(f"  - `{u}` (up to {rec['max_skus']} SKUs; seen in {', '.join(sorted(rec['marketplaces']))})")
        lines.append("  - **Suggested fix:** Upload the missing image file(s) to `icinger.fr` or clear the dead secondary-image URL column before re-uploading.")
    else:
        lines.append("- **Broken image URLs (`300404`):** None reported.")
    lines.append("")

    # P1: GTIN / External Product ID inconsistencies
    lines.append("## 3. External Product ID / GTIN Inconsistencies (`101078`)")
    if gtin_101078:
        for mp, cnt in sorted(gtin_101078.items()):
            lines.append(f"  - `{mp}`: {cnt} SKU(s) reported `101078` (inconsistent external product ID across active Amazon stores).")
        lines.append("  - **Suggested fix:** Cross-check those SKUs' EAN/GTIN column against the primary FR listing / GS1 export before re-uploading.")
    else:
        lines.append("- None reported in analyzed summaries.")
    lines.append("")

    # Info: Review pending & other errors
    lines.append("## 4. Other Errors & Expected Review Notices")
    if review_100521:
        for mp, cnt in sorted(review_100521.items()):
            lines.append(f"- `{mp}`: {cnt} SKUs under standard 48h compliance review (`100521`) — no template fix needed; re-check Manage Inventory after 48h.")
    if other_err_samples:
        for mp, errs in sorted(other_err_samples.items()):
            lines.append(f"- `{mp}` other errors ({len(errs)} groups):")
            for e in errs[:8]:
                lines.append(f"  - {e}")
    if not review_100521 and not other_err_samples:
        lines.append("- None.")
    lines.append("")

    # Manage Inventory audit summary if present
    audit_json = folder / "inventory_audit.json"
    if audit_json.exists():
        lines.append("## 5. Latest Manage Inventory Audit (`inventory_audit.json`)")
        aud = json.loads(audit_json.read_text(encoding="utf-8"))
        for suf, res in sorted(aud.items()):
            lines.append(
                f"- `{suf}`: parents={res.get('found_parents')}/{res.get('expected_parents')}, "
                f"mismatches={len(res.get('count_mismatches', []))}, "
                f"orphaned_parents={len(res.get('orphaned_by_parent', {}))}, "
                f"bad_parent_imgs={len(res.get('bad_parent_imgs', []))}, "
                f"bad_child_imgs={len(res.get('bad_child_imgs', []))}"
            )
        lines.append("")

    plan_path = folder / "remediation_plan.md"
    plan_path.write_text("\n".join(lines), encoding="utf-8")
    print("\n".join(lines))
    print(f"\nSaved remediation plan to: {plan_path}")
    return 0


def _parse_csv_set(val: Optional[str]) -> Optional[Set[str]]:
    if not val:
        return None
    return {x.strip() for x in val.split(",") if x.strip()}


def main() -> int:
    ap = argparse.ArgumentParser(description="Multi-marketplace Seller Central FILLEDNEW batch uploader & auditor")
    sub = ap.add_subparsers(dest="cmd", required=True)

    for name in ("preflight", "submit", "download", "audit", "diagnose"):
        p = sub.add_parser(name)
        p.add_argument("folder", type=Path)
        p.add_argument("--only", default=None, help="Comma-separated suffixes to include (e.g. ES,UK,COM,JP)")
        p.add_argument("--skip", default=None, help="Comma-separated suffixes to exclude (e.g. FR,DE,IT,AE,SA)")
        if name == "preflight":
            p.add_argument("--no-probe", action="store_true")
        if name == "submit":
            p.add_argument("--allow-duplicates", action="store_true", help="Allow uploading templates with duplicate (color, size)")
            p.add_argument("--force", action="store_true", help="Re-upload even if already submitted or summary exists")
        if name == "download":
            p.add_argument("--force", action="store_true", help="Re-download even if summary already exists")
        if name == "audit":
            p.add_argument("--expand-children", action="store_true")
            p.add_argument("--check-inactive", action="store_true")

    args = ap.parse_args()
    only = _parse_csv_set(args.only)
    skip = _parse_csv_set(args.skip)

    if args.cmd == "preflight":
        return cmd_preflight(args.folder, only, skip, args.no_probe)
    if args.cmd == "submit":
        return cmd_submit(args.folder, only, skip, args.allow_duplicates, args.force)
    if args.cmd == "download":
        return cmd_download(args.folder, only, skip, args.force)
    if args.cmd == "audit":
        return cmd_audit(args.folder, only, skip, args.expand_children, args.check_inactive)
    if args.cmd == "diagnose":
        return cmd_diagnose(args.folder, only, skip)
    return 1


if __name__ == "__main__":
    sys.exit(main())
