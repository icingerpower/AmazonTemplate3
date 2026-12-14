#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Seller Central bulk template upload, processing-summary download, and
Manage Inventory audit driver over the persistent Chrome CDP daemon.

Requires `/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py`
to be running (`serve`) so Chrome only prompts "Allow" once per session.

Subcommands:
  preflight <template.xlsm>
  upload    <template.xlsm> [--state-file PATH]
  status    <template.xlsm> [--batch-id ID]
  download  <template.xlsm> [--batch-id ID] [--out PATH]
  audit     <template.xlsm> [--expand-children] [--check-inactive]
"""

from __future__ import annotations

import argparse
import json
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, Optional

CREATE_PAGE_DIR = Path("/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page")
if str(CREATE_PAGE_DIR) not in sys.path:
    sys.path.insert(0, str(CREATE_PAGE_DIR))

from chrome_daemon import send_cmd  # noqa: E402
from template_metadata import (  # noqa: E402
    MARKETPLACE_BY_ID,
    parse_template,
    summary_path_for,
)
from processing_summary_parser import parse_processing_summary  # noqa: E402


def daemon_exec(code: str, timeout: float = 240.0) -> Any:
    resp = send_cmd({"action": "exec", "code": code}, timeout=timeout)
    if not resp.get("ok"):
        raise RuntimeError(resp.get("traceback") or resp.get("error") or "Daemon exec failed")
    return resp.get("result")


def ensure_marketplace(sc_domain: str, country_name: str, return_path: str = "/listing/status") -> Dict[str, Any]:
    code = f"""
sc_domain = {sc_domain!r}
country_name = {country_name!r}
return_path = {return_path!r}

page = state.get("upload_page")
if page is None or page.is_closed():
    page = ctx.new_page()
    state["upload_page"] = page

target_url = f"https://{{sc_domain}}{{return_path}}"
# Always navigate fresh so we never read a stale marketplace header changed in another tab
page.goto(target_url, wait_until="domcontentloaded", timeout=30000)
page.wait_for_timeout(3500)

if "/ap/signin" in page.url:
    result = {{"ok": False, "error": f"Not logged in on {{sc_domain}} (landed on signin page)", "url": page.url}}
else:
    mp = ""
    try:
        mp = page.locator(".dropdown-account-switcher-header-label-regional").first.inner_text(timeout=12000).strip()
    except Exception:
        pass
    if mp != country_name:
        sw_url = f"https://{{sc_domain}}/account-switcher/default/merchantMarketplace?returnTo={{return_path}}"
        page.goto(sw_url, wait_until="domcontentloaded", timeout=30000)
        page.wait_for_timeout(3000)
        row = page.get_by_text(country_name, exact=True).first
        if row.count() == 0:
            row = page.get_by_text(f"{{country_name}} (current)", exact=True).first
        row.wait_for(state="visible", timeout=20000)
        row.click()
        page.wait_for_timeout(800)
        btn = page.get_by_role("button", name="Select Account").first
        if btn.count() == 0:
            btn = page.locator("button:has-text('Select Account'), button:has-text('Select account')").first
        if btn.count() > 0:
            btn.click()
            page.wait_for_load_state("domcontentloaded", timeout=25000)
            page.wait_for_timeout(4000)
        if return_path not in page.url:
            page.goto(target_url, wait_until="domcontentloaded", timeout=30000)
            page.wait_for_timeout(3500)
        mp = page.locator(".dropdown-account-switcher-header-label-regional").first.inner_text(timeout=12000).strip()
    result = {{"ok": mp == country_name, "marketplace": mp, "expected": country_name, "url": page.url}}
"""
    return daemon_exec(code, timeout=120.0)


def upload_template(template_path: Path, state_file: Optional[Path] = None) -> Dict[str, Any]:
    meta = parse_template(template_path)
    target = meta.get("target")
    if not target:
        raise ValueError(f"Unknown primaryMarketplaceId {meta['marketplace_id']!r} in {template_path}")

    sw = ensure_marketplace(target["sc_domain"], target["country_name"], "/product-search/bulk")
    if not sw.get("ok"):
        raise RuntimeError(f"Marketplace switch failed: {sw}")

    code = f"""
import re
file_path = {str(template_path)!r}
expected_mp = {target['country_name']!r}
sc_domain = {target['sc_domain']!r}

page = state["upload_page"]
if "/product-search/bulk" not in page.url:
    page.goto(f"https://{{sc_domain}}/product-search/bulk", wait_until="domcontentloaded", timeout=30000)
    page.wait_for_timeout(3500)

mp = page.locator(".dropdown-account-switcher-header-label-regional").first.inner_text(timeout=5000).strip()
assert mp == expected_mp, f"Marketplace mismatch before upload: expected {{expected_mp!r}}, got {{mp!r}}"

inp = page.locator("kat-file-upload input[type='file']").first
inp.set_input_files(file_path)

# Wait for pre-upload completion and either direct Submit (#submit-feed-button)
# OR Seller Central's Spreadsheet Preview button (#open-upload-preview-btn, used on <=~200-row files)
page.wait_for_function(
    \"\"\"() => {{
        const fu = document.querySelector('kat-file-upload');
        const item = fu && fu.shadowRoot ? fu.shadowRoot.querySelector('kat-file-item[file-status="complete"]') : null;
        const b1 = document.querySelector('#submit-feed-button');
        const b2 = document.querySelector('#open-upload-preview-btn');
        const ok1 = b1 && !b1.hasAttribute('disabled') && !b1.disabled;
        const ok2 = b2 && !b2.hasAttribute('disabled') && !b2.disabled;
        return !!(item && (ok1 || ok2));
    }}\"\"\",
    timeout=90000,
)

page.bring_to_front()
_preview_info = None
if page.locator("#submit-feed-button").count() > 0:
    page.locator("#submit-feed-button").first.click()
else:
    page.locator("#open-upload-preview-btn").first.click()
    # Wait for preview modal validation to finish and #submit-button to be enabled & visible
    page.wait_for_function(
        \"\"\"() => {{
            const m = document.querySelector('kat-modal[visible="true"], kat-modal[visible=""]');
            const txt = m ? (m.innerText || '') : '';
            const loading = /Loading\\.\\.\\./i.test(txt);
            const b = document.querySelector('#submit-button');
            const ok = b && !b.hasAttribute('disabled') && !b.disabled && b.getBoundingClientRect().width > 0;
            return !!(m && !loading && ok);
        }}\"\"\",
        timeout=90000,
    )
    page.wait_for_timeout(1200)
    _preview_info = page.evaluate(
        \"\"\"() => {{
            const m = document.querySelector('kat-modal[visible="true"], kat-modal[visible=""]');
            if (!m) return null;
            const errCols = [];
            for (const h of m.querySelectorAll('.custom-header--error-and-text-container')) {{
                const icon = h.querySelector('kat-icon');
                if (icon && icon.getBoundingClientRect().width > 0 && window.getComputedStyle(icon).display !== 'none') {{
                    errCols.push(h.innerText.trim());
                }}
            }}
            return {{summary: (m.innerText || '').slice(0, 220), errCols}};
        }}\"\"\"
    )
    page.locator("#submit-button").first.click()
    page.wait_for_timeout(2000)
    # If Seller Central pops up "Submit with errors" confirmation, confirm it so Amazon still processes all valid rows
    _confirm_err = page.locator("#submit-products-confirmation-submit-with-errors-btn").first
    try:
        if _confirm_err.count() > 0 and _confirm_err.is_visible():
            _confirm_err.click()
    except Exception:
        pass

# Poll up to 60s for either redirect to /listing/status OR Seller Central's throttle/error alert
import time as _t
_deadline = _t.monotonic() + 60.0
_throttled_msg = None
while _t.monotonic() < _deadline:
    if "/listing/status" in page.url:
        break
    try:
        # Check if preview submit modal offers a "File upload status" button
        _status_btn = page.locator("#submit-modal-file-upload-status-btn").first
        if _status_btn.count() > 0 and _status_btn.is_visible():
            _status_btn.click()
            page.wait_for_timeout(2000)
            continue
        _alert = page.evaluate(\"\"\"() => {{
            const els = Array.from(document.querySelectorAll('kat-alert, [role="alert"]'));
            for (const el of els) {{
                const t = (el.innerText || el.getAttribute('description') || el.getAttribute('header') || '').trim();
                if (/limit of|throttl|THIS_ACCOUNT_UPLOADS_THROTTLED/i.test(t)) return t;
            }}
            return null;
        }}\"\"\")
    except Exception:
        # Navigation in flight — re-check URL on next loop tick
        _alert = None
    if _alert:
        _throttled_msg = _alert
        break
    page.wait_for_timeout(1000)

if _throttled_msg:
    result = {{"ok": False, "throttled": True, "error": _throttled_msg, "marketplace_label": mp, "preview": _preview_info}}
else:
    if "/listing/status" not in page.url:
        raise TimeoutError(f"Timed out waiting for /listing/status after submit (still on {{page.url}})")
    page.wait_for_timeout(4000)
    m = re.search(r"reference_id=(\\d+)", page.url)
    batch_id = m.group(1) if m else None
    if not batch_id:
        batch_id = page.evaluate("() => document.querySelector('[data-cy-id=\\"feed-batch-id:row-1\\"]')?.innerText?.trim() || null")
    result = {{"ok": True, "throttled": False, "marketplace_label": mp, "batch_id": batch_id, "status_url": page.url, "preview": _preview_info}}
"""
    res = daemon_exec(code, timeout=180.0)
    if res.get("throttled"):
        return {
            "file": str(template_path),
            "marketplace": target,
            "ok": False,
            "throttled": True,
            "error": res.get("error"),
        }
    dups = [
        {"parent_sku": f["parent_sku"], "count": len(f["duplicate_color_size"])}
        for f in meta["families"]
        if f["duplicate_color_size"]
    ]
    out = {
        "file": str(template_path),
        "marketplace": target,
        "total_sku_rows": meta["total_sku_rows"],
        "parent_count": meta["parent_count"],
        "preflight_duplicate_color_size": dups,
        "submitted_at": datetime.now(timezone.utc).isoformat(),
        **res,
    }
    if state_file:
        records = {}
        if state_file.exists():
            records = json.loads(state_file.read_text(encoding="utf-8"))
        records[template_path.name] = out
        state_file.write_text(json.dumps(records, ensure_ascii=False, indent=2), encoding="utf-8")
    return out


def check_or_download_summary(
    template_path: Path,
    batch_id: Optional[str] = None,
    download: bool = False,
    out_path: Optional[Path] = None,
) -> Dict[str, Any]:
    meta = parse_template(template_path)
    target = meta["target"]
    sw = ensure_marketplace(target["sc_domain"], target["country_name"], "/listing/status")
    if not sw.get("ok"):
        raise RuntimeError(f"Marketplace switch failed: {sw}")

    dest = out_path or summary_path_for(template_path)
    code = f"""
filename = {template_path.name!r}
batch_id = {batch_id!r}
do_download = {download!r}
dest = {str(dest)!r}

page = state["upload_page"]
page.goto(f"https://{{{target['sc_domain']!r}}}/listing/status" if False else "https://{target['sc_domain']}/listing/status", wait_until="domcontentloaded", timeout=30000)
try:
    page.wait_for_selector('[data-cy-id="feed-batch-id:row-1"]', timeout=20000)
except Exception:
    pass
page.wait_for_timeout(1500)

rows = page.evaluate(\"\"\"() => {{
    return Array.from(document.querySelectorAll('table tbody tr')).map((tr, idx) => {{
        const badge = tr.querySelector('kat-badge');
        const dd = tr.querySelector('kat-dropdown-button');
        const rowNum = idx + 1;
        return {{
            idx,
            file: tr.querySelector(`[data-cy-id="file-name-and-date:row-${{rowNum}}"]`)?.innerText?.trim() || '',
            batchId: tr.querySelector(`[data-cy-id="feed-batch-id:row-${{rowNum}}"]`)?.innerText?.trim() || '',
            counts: tr.querySelector(`[data-cy-id="feed-records-submitted-count:row-${{rowNum}}"]`)?.innerText?.trim() || '',
            status: badge ? badge.getAttribute('label') : null,
            hasDropdown: !!dd
        }};
    }});
}}\"\"\")

matched = None
for r in rows:
    if batch_id and r["batchId"] == str(batch_id):
        matched = r
        break
    if not batch_id and filename in r["file"]:
        matched = r
        break

downloaded = None
if do_download and matched and matched["hasDropdown"]:
    with page.expect_download(timeout=60000) as dl_info:
        page.locator('table tbody tr').nth(matched["idx"]).locator('kat-dropdown-button button[part="dropdown-button-button-0"]').first.click()
    dl = dl_info.value
    dl.save_as(dest)
    downloaded = {{"suggested": dl.suggested_filename, "saved_to": dest}}

result = {{"matched": matched, "downloaded": downloaded}}
"""
    res = daemon_exec(code, timeout=120.0)
    if res.get("downloaded"):
        res["parsed_summary"] = parse_processing_summary(dest)
    return res


def audit_manage_inventory(
    template_path: Path,
    expand_children: bool = False,
    check_inactive: bool = False,
    max_pages: int = 8,
) -> Dict[str, Any]:
    meta = parse_template(template_path)
    target = meta["target"]
    sw = ensure_marketplace(target["sc_domain"], target["country_name"], "/myinventory/inventory")
    if not sw.get("ok"):
        raise RuntimeError(f"Marketplace switch failed: {sw}")

    expected_parents = {
        f["parent_sku"]: {
            "child_count": len(f["children"]),
            "colors": list(f["colors"].keys()),
        }
        for f in meta["families"]
    }
    expected_children = {
        ch["sku"]: {"parent_sku": f["parent_sku"], "color": ch["color"]}
        for f in meta["families"]
        for ch in f["children"]
    }

    code = f"""
sc_domain = {target['sc_domain']!r}
expected_parents = {expected_parents!r}
expected_children = {expected_children!r}
expand_children = {expand_children!r}
check_inactive = {check_inactive!r}
max_pages = {max_pages!r}

inv = state.get("inv_page")
if inv is None or inv.is_closed():
    inv = ctx.new_page()
    state["inv_page"] = inv

found_parents = {{}}
orphaned_by_parent = {{}}
bad_parent_imgs = []
bad_child_imgs = []
child_status_counts = {{}}
inactive_color_checks = []
checked_color_keys = set()

for pg in range(1, max_pages + 1):
    # IMPORTANT: Always use pageSize=25 — larger page sizes skip virtualized DOM rows!
    if pg == 1:
        url = f"https://{{sc_domain}}/myinventory/inventory?fulfilledBy=all&page=1&pageSize=25&sort=date_created_desc&status=all"
    elif "/amazonsell/manage-products" in inv.url:
        url = f"https://{{sc_domain}}/amazonsell/manage-products?view=all&pageSize=25&pageIndex={{pg - 1}}&orderBy=CREATE_DATE&isOrderAscending=false&ref=myi"
    else:
        url = f"https://{{sc_domain}}/myinventory/inventory?fulfilledBy=all&page={{pg}}&pageSize=25&sort=date_created_desc&status=all"
    inv.goto(url, wait_until="domcontentloaded", timeout=35000)
    try:
        inv.wait_for_selector("div.product-cell-container[data-sku], [data-sku]", timeout=20000)
    except Exception:
        pass
    inv.wait_for_timeout(2000)

    # Retry once if Seller Central redirects /myinventory/inventory -> /amazonsell/manage-products mid-evaluate
    rows = []
    for _attempt in range(3):
        try:
            rows = inv.evaluate(\"\"\"() => {{
                const ngCells = Array.from(document.querySelectorAll('div.product-cell-container[data-sku]'));
                const targets = ngCells.length > 0
                    ? ngCells.map(cell => ({{ sku: cell.getAttribute('data-sku'), container: cell.closest('tr, [role="row"]') || cell }}))
                    : Array.from(document.querySelectorAll('[data-sku]'))
                        .filter(el => !el.classList.contains('ngs-dropdown'))
                        .map(el => ({{ sku: el.getAttribute('data-sku'), container: el }}));
                return targets.map(({{ sku, container }}) => {{
                    const img = container.querySelector('img[src*="media-amazon.com/images/"], img[alt="Product image"], img');
                    const txt = (container.innerText || '').replace(/\\s+/g, ' ').trim();
                    const expTitle = container.querySelector('[class*="VariationExpander-module__expanderTitle"]');
                    const srcTxt = expTitle ? (expTitle.innerText || '') : txt;
                    const mVar = srcTxt.match(/(?:Variations|バリエーション|Variationen|Variantes|Varianti|Varianten|Variacje|Varianter|Varyasyonlar)\\s*[\\(（](\\d+)[\\)）]/i)
                        || txt.match(/View\\s+(\\d+)\\s+variation/i)
                        || (expTitle ? srcTxt.match(/[\\(（](\\d+)[\\)）]/) : null);
                    const mAsin = txt.match(/(?:Parent ASIN|ASIN)\\s*[:：]?\\s*([A-Z0-9]{{10}})/);
                    return {{
                        sku,
                        varCount: mVar ? parseInt(mVar[1], 10) : null,
                        asin: mAsin ? mAsin[1] : null,
                        imgSrc: img ? (img.src || '') : '',
                        head: txt.slice(0, 120)
                    }};
                }});
            }}\"\"\")
            break
        except Exception:
            inv.wait_for_timeout(3000)

    parents_to_expand = []
    for r in rows:
        sku = r["sku"]
        if sku in expected_parents:
            prev = found_parents.get(sku)
            # Keep the richer desktop <tr> row (with varCount/asin) rather than letting a mobile/duplicate card overwrite it
            if prev is None or (prev.get("varCount") is None and r.get("varCount") is not None):
                found_parents[sku] = r
            if sku not in parents_to_expand:
                parents_to_expand.append(sku)
            src = r["imgSrc"] or ""
            if prev is None and ("media-amazon.com/images/" not in src or "no-img" in src.lower() or "placeholder" in src.lower()):
                bad_parent_imgs.append({{"parent_sku": sku, "imgSrc": src}})
        elif sku in expected_children:
            psku = expected_children[sku]["parent_sku"]
            orphaned_by_parent.setdefault(psku, []).append(sku)

    if expand_children and parents_to_expand:
        for psku in parents_to_expand:
            exp = inv.locator(f'[data-sku="{{psku}}"] [class*="VariationExpander-module__expanderHeader"]').first
            if exp.count() > 0:
                exp.click()
                inv.wait_for_timeout(1800)

        ch_rows = inv.evaluate(\"\"\"() => {{
            return Array.from(document.querySelectorAll('[data-sku]'))
              .filter(el => !(el.getAttribute('data-sku') || '').startsWith('P-'))
              .map(el => {{
                  const sku = el.getAttribute('data-sku');
                  const img = el.querySelector('img[alt="Product image"]');
                  const txt = (el.innerText || '').replace(/\\s+/g, ' ').trim();
                  return {{
                      sku,
                      imgSrc: img ? img.src : '',
                      hasFix: /Fix listing issue/i.test(txt),
                      head: txt.slice(0, 90)
                  }};
              }});
        }}\"\"\")

        for cr in ch_rows:
            sku = cr["sku"]
            if sku not in expected_children:
                continue
            status_bucket = cr["head"].split("Pradize")[0].strip()[:40]
            child_status_counts[status_bucket] = child_status_counts.get(status_bucket, 0) + 1
            src = cr["imgSrc"] or ""
            if "media-amazon.com/images/" not in src or "no-img" in src.lower() or "placeholder" in src.lower():
                bad_child_imgs.append({{"sku": sku, "imgSrc": src}})

            if check_inactive and cr["hasFix"]:
                info = expected_children[sku]
                ckey = (info["parent_sku"], info["color"])
                if ckey not in checked_color_keys:
                    checked_color_keys.add(ckey)
                    fix_el = inv.locator(f'[data-sku="{{sku}}"]').get_by_text("Fix listing issue").first
                    if fix_el.count() > 0:
                        fix_el.click()
                        inv.wait_for_timeout(3000)
                        drawer_txt = inv.evaluate(\"\"\"() => {{
                            const texts = [];
                            for (const el of document.querySelectorAll('[data-testid^="kat-panel"], [role="dialog"], [class*="Panel"], [class*="Drawer"]')) {{
                                const t = (el.innerText || '').trim();
                                if (t.includes('Fix listing issue') && t.length > 40 && t.length < 6000) texts.push(t);
                            }}
                            return texts[0] || '';
                        }}\"\"\")
                        low = drawer_txt.lower()
                        is_gpsr_only = ("gpsr" in low or "general product safety" in low or "responsible person" in low) and not any(
                            k in low for k in ("white background", "image", "main image", "arrière-plan blanc", "sfondo bianco")
                        )
                        inactive_color_checks.append({{
                            "parent_sku": info["parent_sku"],
                            "color": info["color"],
                            "sample_sku": sku,
                            "gpsr_only": is_gpsr_only,
                            "drawer_excerpt": drawer_txt[:500]
                        }})
                        # Close drawer via Cancel/close button if present
                        close_btn = inv.locator("button:has-text('Cancel'), [aria-label='Close']").first
                        if close_btn.count() > 0:
                            close_btn.click()
                            inv.wait_for_timeout(500)

    if len(found_parents) == len(expected_parents):
        break

missing_parents = [p for p in expected_parents if p not in found_parents]
count_mismatches = []
for psku, exp in expected_parents.items():
    if psku in found_parents and found_parents[psku]["varCount"] != exp["child_count"]:
        count_mismatches.append({{
            "parent_sku": psku,
            "expected": exp["child_count"],
            "actual": found_parents[psku]["varCount"],
            "asin": found_parents[psku]["asin"],
        }})

result = {{
    "pages_scanned": pg,
    "expected_parents": len(expected_parents),
    "found_parents": len(found_parents),
    "missing_parents": missing_parents,
    "count_mismatches": count_mismatches,
    "orphaned_by_parent": {{k: len(v) for k, v in orphaned_by_parent.items()}},
    "bad_parent_imgs": bad_parent_imgs,
    "bad_child_imgs": bad_child_imgs,
    "child_status_counts": child_status_counts,
    "inactive_color_checks": inactive_color_checks,
}}
"""
    return daemon_exec(code, timeout=300.0)


def main() -> int:
    ap = argparse.ArgumentParser(description="Seller Central FILLEDNEW template upload & audit driver")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_pre = sub.add_parser("preflight", help="Parse template metadata & check duplicate (color, size)")
    p_pre.add_argument("template", type=Path)

    p_up = sub.add_parser("upload", help="Switch marketplace and upload FILLEDNEW template")
    p_up.add_argument("template", type=Path)
    p_up.add_argument("--state-file", type=Path, default=None)

    p_st = sub.add_parser("status", help="Check /listing/status for a template or batch ID")
    p_st.add_argument("template", type=Path)
    p_st.add_argument("--batch-id", default=None)

    p_dl = sub.add_parser("download", help="Download Processing Summary and parse error buckets")
    p_dl.add_argument("template", type=Path)
    p_dl.add_argument("--batch-id", default=None)
    p_dl.add_argument("--out", type=Path, default=None)

    p_au = sub.add_parser("audit", help="Audit Manage Inventory for missing/orphaned SKUs, images, and inactive issues")
    p_au.add_argument("template", type=Path)
    p_au.add_argument("--expand-children", action="store_true")
    p_au.add_argument("--check-inactive", action="store_true")
    p_au.add_argument("--max-pages", type=int, default=8)

    args = ap.parse_args()
    if args.cmd == "preflight":
        meta = parse_template(args.template)
        out = {
            "file": meta["file"],
            "marketplace_id": meta["marketplace_id"],
            "content_language": meta["content_language"],
            "target": meta["target"],
            "total_sku_rows": meta["total_sku_rows"],
            "parent_count": meta["parent_count"],
            "duplicate_color_size_families": [
                {"parent_sku": f["parent_sku"], "duplicates": f["duplicate_color_size"]}
                for f in meta["families"]
                if f["duplicate_color_size"]
            ],
        }
        print(json.dumps(out, ensure_ascii=False, indent=2))
    elif args.cmd == "upload":
        print(json.dumps(upload_template(args.template, args.state_file), ensure_ascii=False, indent=2))
    elif args.cmd == "status":
        print(json.dumps(check_or_download_summary(args.template, args.batch_id, download=False), ensure_ascii=False, indent=2))
    elif args.cmd == "download":
        print(json.dumps(check_or_download_summary(args.template, args.batch_id, download=True, out_path=args.out), ensure_ascii=False, indent=2))
    elif args.cmd == "audit":
        print(json.dumps(audit_manage_inventory(args.template, args.expand_children, args.check_inactive, args.max_pages), ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
