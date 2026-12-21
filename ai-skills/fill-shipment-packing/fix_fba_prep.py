#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Fix "Prep category is missing" packaging issues on Amazon Seller Central
Send to Amazon (`confirm_content_step`) workflows via the persistent Chrome CDP daemon.

Requires `/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page/chrome_daemon.py`
to be running (`serve`) so Chrome only prompts "Allow" once per session.

Usage:
  fix_fba_prep.py <workflow_url> [--inspect] [--max-skus N] [--prep-category NONE] [--delay-ms 400]
"""

from __future__ import annotations

import argparse
import json
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, Optional

CREATE_PAGE_DIR = Path("/home/cedric/Applications/AmazonTemplate3/ai-skills/create-page")
if str(CREATE_PAGE_DIR) not in sys.path:
    sys.path.insert(0, str(CREATE_PAGE_DIR))

from chrome_daemon import send_cmd  # noqa: E402

PREP_CATEGORY_LABELS: Dict[str, str] = {
    "ADULT": "Adult",
    "HANGER": "Apparel on hanger",
    "BABY": "Baby products",
    "TEXTILE": "Clothing, fabric, plush and textiles",
    "FRAGILE": "Fragile/glass",
    "LIQUID": "Liquids (non glass)",
    "PERFORATED": "Perforated packaging",
    "GRANULAR": "Powder, pellets and granular",
    "SHARP": "Sharp",
    "SMALL": "Small",
    "SET": "Sold as set",
    "NONE": "No prep needed",
}


def daemon_exec(code: str, timeout: float = 180.0) -> Any:
    resp = send_cmd({"action": "exec", "code": code}, timeout=timeout)
    if not resp.get("ok"):
        raise RuntimeError(resp.get("traceback") or resp.get("error") or "Daemon exec failed")
    return resp.get("result")


def open_and_filter_errors(url: str, force_reload: bool = True) -> Dict[str, Any]:
    """Open the Send to Amazon workflow URL in a dedicated daemon tab and enable error filter."""
    code = rf"""
url = {url!r}
force_reload = {force_reload!r}

page = state.get("fba_packing_page")
if page is None or page.is_closed():
    page = ctx.new_page()
    state["fba_packing_page"] = page

page.bring_to_front()

if force_reload or (url not in page.url):
    import time as _time
    page.goto(url, wait_until="domcontentloaded", timeout=45000)
    # Wait for initial render AND for Send to Amazon's secondary uploaded-file re-render to settle.
    # Live timeline on confirm_content_step?wf=...:
    #   ~4.7s: initial catalog rows render (banner=None)
    #   ~8.1s: SPA clears rows (rows=0) and fetches uploaded-file SKUs + error banner
    #   ~10.0s: uploaded SKUs render with empty [data-testid="packing-template"] (Stage A)
    #   ~11.6s: packing-template hydrates (Stage B) and DOM stabilizes
    try:
        page.wait_for_load_state("networkidle", timeout=20000)
    except Exception:
        pass
    prev_sig = None
    deadline = _time.time() + 45.0
    while _time.time() < deadline:
        sig = page.evaluate(r'''() => {{
            if (location.pathname.includes('/ap/signin')) return {{ signin: true }};
            const rows = document.querySelectorAll('[data-testid="sku-row-information-details"]');
            const spinners = Array.from(document.querySelectorAll('kat-spinner')).filter(s => s.getBoundingClientRect().width > 0 && s.getBoundingClientRect().height > 0).length;
            const templates = Array.from(document.querySelectorAll('[data-testid="packing-template"]'));
            const nonEmptyT = templates.filter(t => t.innerHTML.trim() !== '').length;
            const banner = document.querySelector('[data-testid="file-upload-skus-in-error-banner"]');
            const r0 = rows[0] ? ((rows[0].innerText || '').match(/SKU:\s*([^\n]+)/) || [null, null])[1] : null;
            return {{
                signin: false,
                ready: rows.length > 0 && spinners === 0 && templates.length > 0 && nonEmptyT === templates.length,
                rows: rows.length,
                r0,
                banner: banner ? (banner.innerText || '').trim() : null,
            }};
        }}''')
        if sig.get("signin"):
            break
        if sig.get("ready"):
            if prev_sig is not None and sig["r0"] == prev_sig["r0"] and sig["banner"] == prev_sig["banner"] and sig["rows"] == prev_sig["rows"]:
                break
            prev_sig = sig
            page.wait_for_timeout(4500)
        else:
            prev_sig = None
            page.wait_for_timeout(1000)

if "/ap/signin" in page.url:
    result = {{"ok": False, "error": "Not logged in (redirected to /ap/signin)", "url": page.url}}
else:
    # Close any lingering modal before starting
    try:
        m = page.locator('kat-modal[data-testid="modal-overlay"]').first
        if m.count() > 0 and m.get_attribute("visible") in ("true", ""):
            for sel in ('kat-button[data-testid="packing-template-cancel-button"]', 'kat-button[data-testid="prep-modal-cancel-btn"]'):
                b = m.locator(sel).first
                if b.count() > 0:
                    b.click()
                    page.wait_for_timeout(1000)
                    break
    except Exception:
        pass

    # Check if there is an error banner or filter checkbox
    cb = page.locator('kat-checkbox[data-testid="filter-skus-in-error"]').first
    filter_link = page.locator('kat-link[data-testid="file-upload-skus-in-error-filter-link"]').first
    has_banner_before = page.locator('[data-testid="file-upload-skus-in-error-banner"]').count() > 0

    filter_enabled = False
    if cb.count() > 0:
        is_checked = bool(cb.evaluate("el => Boolean(el.checked)"))
        if not is_checked and (has_banner_before or filter_link.count() > 0):
            import time as _time
            prev_state = page.evaluate(r'''() => {{
                const rows = Array.from(document.querySelectorAll('[data-testid="sku-row-information-details"]'));
                const skus = rows.map(r => {{
                    const m = (r.innerText || '').match(/SKU:\s*([^\n]+)/);
                    return m ? m[1].trim() : '';
                }});
                const prepCount = document.querySelectorAll('[data-testid="sku-action-info-prep-missing-link"]').length;
                return {{
                    skusSig: skus.join('|'),
                    rowCount: rows.length,
                    allPrepMissing: rows.length > 0 && prepCount === rows.length,
                }};
            }}''')
            if filter_link.count() > 0:
                filter_link.click(timeout=15000)
            else:
                cb.click(timeout=15000)
            # Wait for the error-filtered XHR to replace rows AND hydrate Stage B (packing-template non-empty).
            # Note: Do NOT exit early just because prep-missing links exist — unfiltered Page 1 may already
            # contain some prep-missing SKUs before the filter XHR replaces the table!
            t_click = _time.time()
            saw_change = False
            deadline_f = t_click + 35.0
            while _time.time() < deadline_f:
                cur = page.evaluate(r'''() => {{
                    const cb = document.querySelector('kat-checkbox[data-testid="filter-skus-in-error"]');
                    const checked = !!(cb && Boolean(cb.checked));
                    const spinners = Array.from(document.querySelectorAll('kat-spinner')).filter(s => s.getBoundingClientRect().width > 0 && s.getBoundingClientRect().height > 0).length;
                    const rows = Array.from(document.querySelectorAll('[data-testid="sku-row-information-details"]'));
                    const templates = Array.from(document.querySelectorAll('[data-testid="packing-template"]'));
                    const templatesReady = templates.length > 0 && templates.every(t => t.innerHTML.trim() !== '');
                    const skusSig = rows.map(r => {{
                        const m = (r.innerText || '').match(/SKU:\s*([^\n]+)/);
                        return m ? m[1].trim() : '';
                    }}).join('|');
                    return {{
                        checked,
                        spinners,
                        rowCount: rows.length,
                        templatesReady,
                        skusSig,
                    }};
                }}''')
                if cur["skusSig"] != prev_state["skusSig"]:
                    saw_change = True
                ready_now = cur["checked"] and cur["spinners"] == 0 and cur["rowCount"] > 0 and cur["templatesReady"]
                elapsed_f = _time.time() - t_click
                if ready_now:
                    if saw_change:
                        page.wait_for_timeout(800)
                        break
                    # If every visible row was already an error SKU (list legitimately unchanged), allow exit once settled
                    if (prev_state["allPrepMissing"] and elapsed_f >= 3.5) or elapsed_f >= 12.0:
                        break
                page.wait_for_timeout(400)
        elif is_checked:
            # Ensure Stage B has finished hydrating if reusing an already-filtered page
            page.wait_for_function(
                r'''() => {{
                    const rows = document.querySelectorAll('[data-testid="sku-row-information-details"]');
                    if (rows.length === 0) return true;
                    const templates = Array.from(document.querySelectorAll('[data-testid="packing-template"]'));
                    return templates.length > 0 && templates.every(t => t.innerHTML.trim() !== '');
                }}''',
                timeout=25000,
            )
        filter_enabled = bool(cb.evaluate("el => Boolean(el.checked)"))
    elif filter_link.count() > 0:
        filter_link.click(timeout=15000)
        page.wait_for_timeout(4000)
        filter_enabled = True

    snap = page.evaluate(r'''() => {{
        const mpEl = document.querySelector('.dropdown-account-switcher-header-label-regional');
        const banner = document.querySelector('[data-testid="file-upload-skus-in-error-banner"]');
        const bannerText = banner ? (banner.innerText || '').trim() : null;
        const m = bannerText ? bannerText.match(/\((\d+)\)/) : null;
        const bannerCount = m ? parseInt(m[1], 10) : (bannerText ? -1 : 0);
        const paging = document.querySelector('[data-testid="sku-old-paging"]');
        const pageDiv = paging ? Array.from(paging.children).find(c => /^Page\s+\d+$/i.test((c.innerText || '').trim())) : null;
        const pageNum = pageDiv ? parseInt((pageDiv.innerText || '').match(/\d+/)[0], 10) : 1;
        const rows = Array.from(document.querySelectorAll('[data-testid="sku-row-information-details"]')).map(r => {{
            const txt = (r.innerText || '').trim();
            const skuM = txt.match(/SKU:\s*([^\n]+)/);
            const prepLink = r.querySelector('[data-testid="sku-action-info-prep-missing-link"]');
            const actionCol = r.querySelector('[data-testid="sku-row-col-action-info"]');
            return {{
                sku: skuM ? skuM[1].trim() : null,
                hasPrepMissing: !!prepLink,
                actionText: actionCol ? (actionCol.innerText || '').trim().replace(/\s+/g, ' ').slice(0, 140) : '',
            }};
        }});
        return {{
            url: location.href,
            marketplace: mpEl ? mpEl.innerText.trim() : null,
            bannerText,
            bannerCount,
            pageNum,
            rowCount: rows.length,
            prepMissingCount: rows.filter(r => r.hasPrepMissing).length,
            prepMissingSkus: rows.filter(r => r.hasPrepMissing).map(r => r.sku),
            nonPrepRows: rows.filter(r => !r.hasPrepMissing),
        }};
    }}''')
    snap["ok"] = True
    snap["filter_enabled"] = filter_enabled
    result = snap
"""
    return daemon_exec(code, timeout=120.0)


def fix_next_prep_sku(prep_category: str = "NONE", delay_ms: int = 400) -> Dict[str, Any]:
    """Fix the first visible 'Prep category is missing' SKU on the current page."""
    label = PREP_CATEGORY_LABELS.get(prep_category, "No prep needed")
    code = rf"""
prep_value = {prep_category!r}
prep_label = {label!r}
delay_ms = {delay_ms!r}

page = state["fba_packing_page"]

# Locate first row containing a prep-missing link
target_info = page.evaluate(r'''() => {{
    const rows = Array.from(document.querySelectorAll('[data-testid="sku-row-information-details"]'));
    for (let i = 0; i < rows.length; i++) {{
        const link = rows[i].querySelector('[data-testid="sku-action-info-prep-missing-link"]');
        if (link) {{
            const txt = (rows[i].innerText || '').trim();
            const skuM = txt.match(/SKU:\s*([^\n]+)/);
            return {{
                found: true,
                rowIndex: i,
                sku: skuM ? skuM[1].trim() : null,
                remainingOnPageBefore: document.querySelectorAll('[data-testid="sku-action-info-prep-missing-link"]').length,
            }};
        }}
    }}
    return {{ found: false, remainingOnPageBefore: 0 }};
}}''')

if not target_info["found"]:
    result = {{"ok": True, "done_on_page": True}}
else:
    sku = target_info["sku"]
    before_count = target_info["remainingOnPageBefore"]

    # Step 1: Click "Prep category is missing" link
    link = page.locator('[data-testid="sku-action-info-prep-missing-link"]').first
    link.scroll_into_view_if_needed()
    link.click()

    # Step 2: Wait for modal to settle into either:
    #   - 'dropdown': prep category dropdown with async options populated
    #   - 'preselected': US modal already showing [data-testid="prep-instruction"] + enabled Save #1
    #   - 'packing': modal already in Stage 2 ("Packing details")
    modal_state = page.wait_for_function(
        r'''(expectedVal) => {{
            const m = document.querySelector('kat-modal[data-testid="modal-overlay"]');
            if (!m || (m.getAttribute('visible') !== 'true' && m.getAttribute('visible') !== '')) return false;
            const dd = m.querySelector('kat-dropdown[data-testid="prep-guidance-prep-category-dropdown"]');
            if (dd) {{
                const sr = dd.shadowRoot;
                if (sr && sr.querySelector(`kat-option[value="${{expectedVal}}"]`)) return 'dropdown';
                const attrOpts = dd.getAttribute('options') || '';
                if (attrOpts.includes(`"${{expectedVal}}"`)) return 'dropdown';
                return false;
            }}
            const save1 = m.querySelector('kat-button[data-testid="prep-category-update-btn"]');
            const instr = m.querySelector('[data-testid="prep-instruction"]');
            if (save1 && instr && !(save1.disabled || save1.hasAttribute('disabled'))) {{
                return 'preselected';
            }}
            const save2 = m.querySelector('kat-button[data-testid="packing-template-save-button"]');
            if (save2) return 'packing';
            return false;
        }}''',
        arg=prep_value,
        timeout=25000,
    ).json_value()

    modal_sku = page.evaluate(r'''() => {{
        const el = document.querySelector('kat-modal[data-testid="modal-overlay"] [data-testid="msku"]');
        if (!el) return null;
        const m = (el.innerText || '').match(/SKU:\s*([^\n]+)/);
        return m ? m[1].trim() : (el.innerText || '').trim();
    }}''')

    if modal_state == "preselected":
        # Verify the preselected instruction matches desired prep_value; if not, restart selection
        instr_text = (page.evaluate(r'''() => {{
            const el = document.querySelector('kat-modal[data-testid="modal-overlay"] [data-testid="prep-instruction"]');
            return el ? ((el.getAttribute('text') || '') + ' ' + (el.innerText || '')).trim() : '';
        }}''') or "").lower()
        matches_desired = (prep_value == "NONE" and "no prep" in instr_text)
        if not matches_desired:
            restart = page.locator('kat-modal[data-testid="modal-overlay"] [data-testid="back-to-questionnaire-link"]').first
            if restart.count() > 0:
                restart.click()
                page.wait_for_function(
                    r'''(expectedVal) => {{
                        const m = document.querySelector('kat-modal[data-testid="modal-overlay"]');
                        if (!m) return false;
                        const dd = m.querySelector('kat-dropdown[data-testid="prep-guidance-prep-category-dropdown"]');
                        if (!dd) return false;
                        const sr = dd.shadowRoot;
                        if (sr && sr.querySelector(`kat-option[value="${{expectedVal}}"]`)) return true;
                        const attrOpts = dd.getAttribute('options') || '';
                        return attrOpts.includes(`"${{expectedVal}}"`);
                    }}''',
                    arg=prep_value,
                    timeout=15000,
                )
                modal_state = "dropdown"

    if modal_state == "dropdown":
        # Step 3: Select prep category (default: "No prep needed" / value "NONE")
        dd = page.locator('kat-modal[data-testid="modal-overlay"] kat-dropdown[data-testid="prep-guidance-prep-category-dropdown"]').first
        header = dd.locator('[part="dropdown-header"]').first
        if header.count() > 0:
            header.click()
        else:
            dd.click()
        opt = dd.locator(f'kat-option[value="{{prep_value}}"]').first
        if opt.count() == 0:
            opt = dd.locator('[role="option"]', has_text=prep_label).first
        try:
            opt.wait_for(state="visible", timeout=4000)
        except Exception:
            # Retry opening dropdown once in case the initial click landed before Katal attached listeners
            if header.count() > 0:
                header.click()
            else:
                dd.click()
            opt.wait_for(state="visible", timeout=10000)
        opt.scroll_into_view_if_needed()
        opt.click()

        # Wait for selection to apply and Save #1 button to be enabled.
        # UK/EU keeps kat-dropdown mounted with value===expectedVal; US replaces kat-dropdown with
        # [data-testid="prep-instruction"] / [data-testid="back-to-questionnaire-link"].
        page.wait_for_function(
            r'''(expectedVal) => {{
                const m = document.querySelector('kat-modal[data-testid="modal-overlay"]');
                if (!m) return false;
                const btn = m.querySelector('kat-button[data-testid="prep-category-update-btn"]');
                if (!btn) return false;
                const disabled = btn.disabled || btn.hasAttribute('disabled');
                if (disabled) return false;
                const dd = m.querySelector('kat-dropdown[data-testid="prep-guidance-prep-category-dropdown"]');
                if (dd) return dd.value === expectedVal;
                return Boolean(m.querySelector('[data-testid="prep-instruction"], [data-testid="back-to-questionnaire-link"]'));
            }}''',
            arg=prep_value,
            timeout=15000,
        )

    if modal_state in ("dropdown", "preselected"):
        # Step 4: Click Save #1 ("Prepare your FBA items" modal)
        save1 = page.locator('kat-modal[data-testid="modal-overlay"] kat-button[data-testid="prep-category-update-btn"]').first
        save1.click()

    # Step 5: Wait for transition to "Packing details" modal (or modal self-close).
    # Do NOT exit immediately if Save #2 renders transiently disabled during Stage 2 mount;
    # wait for Save #2 to become enabled unless it stays disabled with no danger alert.
    import time as _time
    transition = None
    first_disabled_at = None
    t_stage2_deadline = _time.time() + 25.0
    while _time.time() < t_stage2_deadline:
        st2 = page.evaluate(r'''() => {{
            const m = document.querySelector('kat-modal[data-testid="modal-overlay"]');
            if (!m || m.getAttribute('visible') === 'false') return {{ state: 'closed' }};
            const save2 = m.querySelector('kat-button[data-testid="packing-template-save-button"]');
            if (!save2) return {{ state: 'waiting' }};
            const dis = Boolean(save2.disabled || save2.hasAttribute('disabled'));
            const hasAlert = Boolean(m.querySelector('kat-alert[data-testid="packing-template-danger-alert"]'));
            const prepNow = document.querySelectorAll('[data-testid="sku-action-info-prep-missing-link"]').length;
            return {{ state: dis ? 'disabled' : 'enabled', hasAlert, prepNow }};
        }}''')
        if st2["state"] == "closed":
            transition = "closed"
            break
        if st2["state"] == "enabled":
            transition = "packing_save_enabled"
            break
        if st2["state"] == "disabled":
            if not st2["hasAlert"] and st2["prepNow"] < before_count:
                transition = "packing_save_disabled"
                break
            if first_disabled_at is None:
                first_disabled_at = _time.time()
            elif _time.time() - first_disabled_at >= 6.0:
                transition = "packing_save_disabled"
                break
        else:
            first_disabled_at = None
        page.wait_for_timeout(200)
    if transition is None:
        raise TimeoutError("Timed out waiting for transition to Packing details modal")

    saw_danger_alert = False
    save2_clicked = False
    close_clicked = False

    if transition == "packing_save_enabled":
        # Check if the expected stale "Prep category for this SKU is missing" alert is shown (logged for notes, ignored as instructed)
        saw_danger_alert = bool(page.evaluate(r'''() => {{
            return !!document.querySelector('kat-modal[data-testid="modal-overlay"] kat-alert[data-testid="packing-template-danger-alert"]');
        }}'''))
        # Step 6: Click Save #2 (ignoring the spurious danger alert)
        save2 = page.locator('kat-modal[data-testid="modal-overlay"] kat-button[data-testid="packing-template-save-button"]').first
        save2.click()
        save2_clicked = True

        # Wait until Save #2 becomes disabled AND danger alert clears (or modal closes)
        page.wait_for_function(
            r'''() => {{
                const m = document.querySelector('kat-modal[data-testid="modal-overlay"]');
                if (!m || m.getAttribute('visible') === 'false') return true;
                const save2 = m.querySelector('kat-button[data-testid="packing-template-save-button"]');
                if (!save2) return true;
                const dis = Boolean(save2.disabled || save2.hasAttribute('disabled'));
                const hasAlert = Boolean(m.querySelector('kat-alert[data-testid="packing-template-danger-alert"]'));
                return dis && !hasAlert;
            }}''',
            timeout=25000,
        )

    # Step 7: Click Close if modal is still open
    still_open = bool(page.evaluate(r'''() => {{
        const m = document.querySelector('kat-modal[data-testid="modal-overlay"]');
        return !!(m && (m.getAttribute('visible') === 'true' || m.getAttribute('visible') === ''));
    }}'''))
    if still_open:
        close_btn = page.locator('kat-modal[data-testid="modal-overlay"] kat-button[data-testid="packing-template-cancel-button"]').first
        if close_btn.count() == 0:
            close_btn = page.locator('kat-modal[data-testid="modal-overlay"] kat-button[data-testid="prep-modal-cancel-btn"]').first
        close_btn.click()
        close_clicked = True
        page.wait_for_function(
            r'''() => {{
                const m = document.querySelector('kat-modal[data-testid="modal-overlay"]');
                return !m || m.getAttribute('visible') === 'false';
            }}''',
            timeout=15000,
        )

    # Wait briefly for row update + banner decrement
    page.wait_for_function(
        r'''(prevCount) => {{
            const now = document.querySelectorAll('[data-testid="sku-action-info-prep-missing-link"]').length;
            return now < prevCount;
        }}''',
        arg=before_count,
        timeout=15000,
    )
    if delay_ms > 0:
        page.wait_for_timeout(delay_ms)

    post = page.evaluate(r'''() => {{
        const banner = document.querySelector('[data-testid="file-upload-skus-in-error-banner"]');
        const bannerText = banner ? (banner.innerText || '').trim() : null;
        const m = bannerText ? bannerText.match(/\((\d+)\)/) : null;
        return {{
            bannerText,
            bannerCount: m ? parseInt(m[1], 10) : (bannerText ? -1 : 0),
            remainingOnPageAfter: document.querySelectorAll('[data-testid="sku-action-info-prep-missing-link"]').length,
        }};
    }}''')

    result = {{
        "ok": True,
        "done_on_page": False,
        "sku": sku,
        "modal_sku": modal_sku,
        "transition": transition,
        "saw_danger_alert": saw_danger_alert,
        "save2_clicked": save2_clicked,
        "close_clicked": close_clicked,
        "remaining_on_page_before": before_count,
        "remaining_on_page_after": post["remainingOnPageAfter"],
        "banner_text": post["bannerText"],
        "banner_count": post["bannerCount"],
    }}
"""
    return daemon_exec(code, timeout=120.0)


def go_next_page() -> Dict[str, Any]:
    """Advance pagination by one page if possible; returns new page snapshot."""
    code = r"""
page = state["fba_packing_page"]

cur_info = page.evaluate(r'''() => {
    const p = document.querySelector('[data-testid="sku-old-paging"]');
    if (!p) return { pageNum: null, firstSku: null, hasNext: false };
    const d = Array.from(p.children).find(c => /^Page\s+\d+$/i.test((c.innerText || '').trim()));
    const pageNum = d ? parseInt((d.innerText || '').match(/\d+/)[0], 10) : null;
    const nextA = Array.from(p.querySelectorAll('a')).find(a => /Next/i.test(a.innerText || ''));
    const r0 = document.querySelector('[data-testid="sku-row-information-details"]');
    const m = r0 ? (r0.innerText || '').match(/SKU:\s*([^\n]+)/) : null;
    return { pageNum, firstSku: m ? m[1].trim() : null, hasNext: !!nextA };
}''')

if not cur_info["hasNext"] or cur_info["pageNum"] is None:
    result = {"moved": False, "reason": "no_next_link", **cur_info}
else:
    target_page = cur_info["pageNum"] + 1
    page.locator('[data-testid="sku-old-paging"] a', has_text="Next").first.click()
    try:
        page.wait_for_function(
            r'''(targetPage) => {
                const p = document.querySelector('[data-testid="sku-old-paging"]');
                if (!p) return false;
                const d = Array.from(p.children).find(c => new RegExp('^Page\\s+' + targetPage + '$', 'i').test((c.innerText || '').trim()));
                const rows = document.querySelectorAll('[data-testid="sku-row-information-details"]');
                if (!d || rows.length === 0) return false;
                const templates = Array.from(document.querySelectorAll('[data-testid="packing-template"]'));
                return templates.length > 0 && templates.every(t => t.innerHTML.trim() !== '');
            }''',
            arg=target_page,
            timeout=25000,
        )
        page.wait_for_timeout(1500)
        snap = page.evaluate(r'''() => {
            const rows = Array.from(document.querySelectorAll('[data-testid="sku-row-information-details"]')).map(r => {
                const txt = (r.innerText || '').trim();
                const skuM = txt.match(/SKU:\s*([^\n]+)/);
                const prepLink = r.querySelector('[data-testid="sku-action-info-prep-missing-link"]');
                const actionCol = r.querySelector('[data-testid="sku-row-col-action-info"]');
                return {
                    sku: skuM ? skuM[1].trim() : null,
                    hasPrepMissing: !!prepLink,
                    actionText: actionCol ? (actionCol.innerText || '').trim().replace(/\s+/g, ' ').slice(0, 140) : '',
                };
            });
            return {
                rowCount: rows.length,
                prepMissingCount: rows.filter(r => r.hasPrepMissing).length,
                nonPrepRows: rows.filter(r => !r.hasPrepMissing),
            };
        }''')
        result = {"moved": True, "pageNum": target_page, **snap}
    except Exception:
        result = {"moved": False, "reason": "last_page_reached", "pageNum": cur_info["pageNum"]}
"""
    return daemon_exec(code, timeout=60.0)


def main() -> int:
    ap = argparse.ArgumentParser(description="Fix 'Prep category is missing' SKUs in Seller Central Send to Amazon.")
    ap.add_argument("url", help="Send to Amazon confirm_content_step URL (with ?wf=...)")
    ap.add_argument("--inspect", "--dry-run", dest="inspect", action="store_true", help="Only inspect error SKUs without making changes")
    ap.add_argument("--max-skus", type=int, default=0, help="Maximum SKUs to fix in this run (0 = unlimited)")
    ap.add_argument("--prep-category", default="NONE", choices=sorted(PREP_CATEGORY_LABELS.keys()), help="Prep category value to select (default: NONE = 'No prep needed')")
    ap.add_argument("--delay-ms", type=int, default=200, help="Delay in ms between SKUs (default: 200)")
    ap.add_argument("--no-initial-reload", action="store_true", help="Reuse already-loaded workflow page if already open on the exact URL")
    args = ap.parse_args()

    t0 = time.time()
    init = open_and_filter_errors(args.url, force_reload=not args.no_initial_reload)
    if not init.get("ok"):
        print(json.dumps(init, ensure_ascii=False, indent=2), file=sys.stderr)
        return 1

    print(
        f"[init] mp={init.get('marketplace')} banner={init.get('bannerText')!r} "
        f"page={init.get('pageNum')} rows={init.get('rowCount')} "
        f"prep_missing_on_page1={init.get('prepMissingCount')}",
        flush=True,
    )

    if args.inspect:
        print(json.dumps(init, ensure_ascii=False, indent=2))
        return 0

    fixed_skus: List[str] = []
    recovered_errors: List[Dict[str, Any]] = []
    aborted = False
    consecutive_errors = 0
    refresh_rounds = 0
    last_banner_text = init.get("bannerText")
    last_banner_count = init.get("bannerCount", 0)
    remaining_non_prep: List[Dict[str, Any]] = (
        init.get("nonPrepRows", []) if init.get("filter_enabled") and last_banner_count != 0 else []
    )

    while True:
        if args.max_skus and len(fixed_skus) >= args.max_skus:
            print(f"[stop] Reached --max-skus={args.max_skus}", flush=True)
            break

        try:
            step = fix_next_prep_sku(prep_category=args.prep_category, delay_ms=args.delay_ms)
            consecutive_errors = 0
        except Exception as ex:
            consecutive_errors += 1
            err_msg = str(ex)
            print(f"[error #{consecutive_errors}] {err_msg}", file=sys.stderr, flush=True)
            recovered_errors.append({"error": err_msg, "after_fixed": len(fixed_skus)})
            if consecutive_errors >= 3:
                print("[abort] 3 consecutive errors; stopping.", file=sys.stderr, flush=True)
                aborted = True
                break
            # Recover by reloading workflow URL & re-enabling error filter
            rec = open_and_filter_errors(args.url, force_reload=True)
            last_banner_text = rec.get("bannerText")
            last_banner_count = rec.get("bannerCount", 0)
            continue

        if not step.get("done_on_page"):
            sku = step.get("sku") or step.get("modal_sku") or "UNKNOWN"
            fixed_skus.append(sku)
            last_banner_text = step.get("banner_text")
            last_banner_count = step.get("banner_count", 0)
            print(
                f"[{len(fixed_skus)}] Fixed {sku} "
                f"(page_left={step.get('remaining_on_page_after')}, banner={last_banner_text!r}, "
                f"alert={step.get('saw_danger_alert')})",
                flush=True,
            )
            continue

        # Zero prep-missing links left on current page.
        # Reload Page 1 with error filter so fixed rows drop off and the next unfixed SKUs hydrate on Page 1.
        refresh_rounds += 1
        print(f"[refresh #{refresh_rounds}] Current page cleared; reloading workflow URL to hydrate remaining error SKUs on Page 1...", flush=True)
        snap = open_and_filter_errors(args.url, force_reload=True)
        if not snap.get("ok"):
            recovered_errors.append({"error": snap.get("error", "reload_failed")})
            aborted = True
            break
        last_banner_text = snap.get("bannerText")
        last_banner_count = snap.get("bannerCount", 0)
        remaining_non_prep = (
            snap.get("nonPrepRows", []) if snap.get("filter_enabled") and last_banner_count != 0 else []
        )
        print(
            f"[refresh #{refresh_rounds}] banner={last_banner_text!r} rows={snap.get('rowCount')} "
            f"prep_missing_on_page1={snap.get('prepMissingCount')}",
            flush=True,
        )

        if snap.get("prepMissingCount", 0) > 0:
            continue

        # Page 1 has 0 prep-missing links. If banner still reports errors, scan subsequent pages just in case.
        if last_banner_count == 0 or not last_banner_text:
            print("[done] Error banner cleared — zero SKUs with errors remaining!", flush=True)
            break

        found_more_prep = False
        for _ in range(10):
            nxt = go_next_page()
            if not nxt.get("moved"):
                break
            if nxt.get("prepMissingCount", 0) > 0:
                print(
                    f"[page {nxt.get('pageNum')}] Found {nxt.get('prepMissingCount')} prep-missing SKU(s); continuing.",
                    flush=True,
                )
                found_more_prep = True
                break
            remaining_non_prep.extend(nxt.get("nonPrepRows", []))

        if not found_more_prep:
            print(
                f"[done] No more 'Prep category is missing' SKUs found. Remaining banner: {last_banner_text!r}",
                flush=True,
            )
            break

    elapsed = round(time.time() - t0, 1)
    summary = {
        "ok": not aborted,
        "url": args.url,
        "prep_category": args.prep_category,
        "fixed_count": len(fixed_skus),
        "fixed_skus": fixed_skus,
        "remaining_banner_text": last_banner_text,
        "remaining_banner_count": last_banner_count,
        "remaining_non_prep_count": len(remaining_non_prep),
        "remaining_non_prep_sample": remaining_non_prep[:15],
        "recovered_errors": recovered_errors,
        "elapsed_sec": elapsed,
    }
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0 if not aborted else 2


if __name__ == "__main__":
    sys.exit(main())
