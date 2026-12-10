#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Unified SINGLE-CONNECTION Chrome CDP workflow for batch 01 (`1062483623341.html`):
Performs all browser inspections inside ONE `attach_user_chrome()` connection:
  1. Extracts 100% of the real `商品详情` description images, `detailUrl` HTML/JSONP
     images, `商品评价` review images, and supplier `page/contactinfo.htm` details
     from `https://detail.1688.com/offer/1062483623341.html` so we see the exact
     real product photos of `粉色拖尾` and `蓝色拖尾` without inventing anything.
  2. Navigates to `https://codeonline-gtin.gs1.fr/dashboard/list`, imports
     `Modele_import_GS1__FranceFILLED.xlsx` (8 variations), waits for GTIN
     generation, exports `Mes-derniers-produits-*.xlsx`, and writes `gtins.json`.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import time
from pathlib import Path
from typing import List

import requests
from playwright.sync_api import sync_playwright

from chrome_cdp import CaptchaBlockedError, ChromeCdpUnavailableError, check_for_captcha_or_login, resolve_cdp_endpoint
from gs1_gtin_manager import GS1_LIST_URL, parse_export_xlsx

BATCH_DIR = Path("/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/01-lolita-jsk-dress")
SPEC_JSON = BATCH_DIR / "gs1_variations_spec.json"
IMPORT_XLSX = BATCH_DIR / "Modele_import_GS1__FranceFILLED.xlsx"
DATA_1688_DIR = BATCH_DIR / "1688_data"
TRUTH_DIR = DATA_1688_DIR / "desc_truth"


def clean_img_url(u: str) -> str:
    if not u:
        return ""
    if u.startswith("//"):
        u = "https:" + u
    u = re.sub(r"(\.(?:jpg|jpeg|png|webp))_.*$", r"\1", u, flags=re.I)
    u = re.sub(r"\.\d+x\d+(\.(?:jpg|jpeg|png|webp))$", r"\1", u, flags=re.I)
    return u


def download_truth_images(urls: List[str], prefix: str = "truth") -> List[str]:
    TRUTH_DIR.mkdir(parents=True, exist_ok=True)
    sess = requests.Session()
    sess.headers.update({
        "User-Agent": "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/136.0.0.0 Safari/537.36",
        "Referer": "https://detail.1688.com/",
    })
    saved: List[str] = []
    seen = set()
    idx = 1
    for raw in urls:
        u = clean_img_url(raw)
        if not u or not u.startswith("http") or u in seen:
            continue
        if any(skip in u for skip in ("tps-", "avatar", "icon", "logo", "favicon", "lazyload", "1x1")):
            continue
        seen.add(u)
        ext = ".png" if ".png" in u.lower() else ".jpg"
        dst = TRUTH_DIR / f"{prefix}_{idx:02d}{ext}"
        try:
            r = sess.get(u, timeout=20)
            if r.status_code == 200 and len(r.content) > 6000:
                dst.write_bytes(r.content)
                saved.append(str(dst))
                idx += 1
        except Exception:
            pass
    return saved


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--connect-timeout-ms", type=int, default=45000)
    ap.add_argument("--only-gs1", action="store_true", help="Skip 1688 scrape if already saved and run GS1 GTIN import/export only")
    ap.add_argument("--skip-gs1", action="store_true")
    args = ap.parse_args()

    spec = json.loads(SPEC_JSON.read_text(encoding="utf-8"))
    variations = spec["variations"]

    endpoint = resolve_cdp_endpoint()
    pw = sync_playwright().start()
    try:
        print(f"Connecting to Chrome CDP ({endpoint}) — click 'Allow' in Chrome if prompted...", flush=True)
        browser = pw.chromium.connect_over_cdp(endpoint, timeout=args.connect_timeout_ms)
        if not browser.contexts:
            raise ChromeCdpUnavailableError("No browser contexts exposed.")
        ctx = browser.contexts[0]

        pg = None
        opened_1688 = False
        if not args.only_gs1:
            existing_1688 = None
            for p in ctx.pages:
                if "1062483623341" in (p.url or ""):
                    existing_1688 = p
                    break
            pg = existing_1688 if existing_1688 is not None else ctx.new_page()
            opened_1688 = existing_1688 is None

        try:
            saved_truth = []
            info_1688 = {}
            contact_url = None
            if not args.only_gs1:
                if opened_1688:
                    print("[1/2] Opening 1688 offer 1062483623341.html ...", flush=True)
                    pg.goto("https://detail.1688.com/offer/1062483623341.html", wait_until="domcontentloaded", timeout=35000)
                    time.sleep(3.2)
                else:
                    print("[1/2] Reusing already-open 1688 offer tab ...", flush=True)

                check_for_captcha_or_login(pg, "1688-offer")

                # Scroll progressively to load lazy 商品详情 & 商品评价 images + iframes/shadowDOM
                for y in (700, 1500, 2400, 3400, 4600, 6000, 7800):
                    pg.evaluate(f"window.scrollTo(0, {y})")
                    time.sleep(0.75)

                info_1688 = pg.evaluate(
                    """() => {
                        const collectImgs = (root) => {
                            let out = [];
                            if (!root || !root.querySelectorAll) return out;
                            for (const el of root.querySelectorAll('img, [style*="background-image"]')) {
                                for (const a of ['src', 'data-lazyload-src', 'data-src', 'data-ks-lazyload']) {
                                    const v = el.getAttribute && el.getAttribute(a);
                                    if (v) out.push(v);
                                }
                                const st = el.getAttribute && el.getAttribute('style');
                                if (st && st.includes('url(')) {
                                    const m = st.match(/url\\(["']?([^"')]+)["']?\\)/);
                                    if (m) out.push(m[1]);
                                }
                            }
                            for (const n of root.querySelectorAll('*')) {
                                if (n.shadowRoot) out = out.concat(collectImgs(n.shadowRoot));
                            }
                            return out;
                        };

                        const domImgs = collectImgs(document);
                        let ctxStr = '';
                        try { ctxStr = JSON.stringify(window.context || window.__INIT_DATA || {}); } catch (e) {}
                        const html = document.documentElement.innerHTML || '';
                        const combined = ctxStr + '\\n' + html;

                        const detailUrls = Array.from(new Set(
                            (combined.match(/https?:\\/\\/[^"'\\s\\\\]+(?:offerdetail|detail_desc|itemcdn|dsc\\.taobaocdn|h5api)[^"'\\s\\\\]*/gi) || [])
                        ));
                        const ibankImgs = Array.from(new Set(
                            (combined.match(/https?:\\/\\/[^"'\\s\\\\)]*alicdn\\.com\\/img\\/[^"'\\s\\\\)]+/gi) || [])
                        ));
                        const shopUrls = Array.from(new Set((combined.match(/https?:\\/\\/shop[a-z0-9]+\\.1688\\.com[^"'\\s<>\\\\]*/gi) || [])));
                        const winport = Array.from(new Set((combined.match(/https?:\\/\\/(?!detail|www|s|login|sec|purchase|work|amos|alicdn|cbu01)[a-z0-9-]+\\.1688\\.com\\/page\\/contactinfo\\.htm/gi) || [])));
                        const text = document.body ? document.body.innerText.slice(0, 15000) : '';
                        return { domImgs: Array.from(new Set(domImgs)), detailUrls, ibankImgs, shopUrls: shopUrls.slice(0, 15), winport: winport.slice(0, 10), text };
                    }"""
                )

                frame_imgs: List[str] = []
                for fr in pg.frames:
                    if fr == pg.main_frame:
                        continue
                    try:
                        f_urls = fr.evaluate(
                            """() => Array.from(document.querySelectorAll('img')).map(
                                im => im.getAttribute('data-lazyload-src') || im.getAttribute('data-src') || im.getAttribute('src') || ''
                            ).filter(Boolean)"""
                        )
                        frame_imgs.extend(f_urls)
                    except Exception:
                        pass

                fetched_desc_imgs: List[str] = []
                for d_url in info_1688.get("detailUrls", [])[:6]:
                    try:
                        txt = pg.evaluate(
                            """async (u) => {
                                try {
                                    const r = await fetch(u, { credentials: 'include' });
                                    return await r.text();
                                } catch (e) { return ''; }
                            }""",
                            d_url,
                        )
                        if txt:
                            fetched_desc_imgs.extend(re.findall(r"https?://[^\"'\\s<>]+?\.(?:jpg|jpeg|png|webp)", txt, flags=re.I))
                    except Exception:
                        pass

                all_1688_imgs = (
                    fetched_desc_imgs
                    + frame_imgs
                    + info_1688.get("domImgs", [])
                    + info_1688.get("ibankImgs", [])
                )
                saved_truth = download_truth_images(all_1688_imgs, "truth")
                print(f"  Downloaded {len(saved_truth)} unique 1688 truth images -> {TRUTH_DIR}", flush=True)

                if info_1688.get("winport"):
                    contact_url = info_1688["winport"][0]
                elif info_1688.get("shopUrls"):
                    m = re.match(r"^(https?://shop[a-z0-9]+\.1688\.com)", info_1688["shopUrls"][0], re.I)
                    if m:
                        contact_url = m.group(1) + "/page/contactinfo.htm"

            contact_data = {}
            nav_pg = ctx.new_page()
            try:
                if contact_url and not args.only_gs1:
                    print(f"  Waiting 6.8s then opening {contact_url} ...", flush=True)
                    time.sleep(6.8)
                    nav_pg.goto(contact_url, wait_until="domcontentloaded", timeout=30000)
                    time.sleep(3.0)
                    check_for_captcha_or_login(nav_pg, "1688-contactinfo")
                    contact_data = {
                        "url": nav_pg.url,
                        "text": nav_pg.evaluate("() => document.body ? document.body.innerText.slice(0, 5000) : ''"),
                    }
                    DATA_1688_DIR.mkdir(parents=True, exist_ok=True)
                    (DATA_1688_DIR / "supplier_and_desc_1688.json").write_text(
                        json.dumps(
                            {
                                "detailUrls": info_1688.get("detailUrls", []),
                                "savedTruthImages": saved_truth,
                                "offerText": info_1688.get("text", ""),
                                "contact": contact_data,
                            },
                            ensure_ascii=False,
                            indent=2,
                        ),
                        encoding="utf-8",
                    )

                # --- PART 2: GS1 France CodeOnline Creation & Export (Self-Healing Single-Connection) ---
                if not args.skip_gs1:
                    import openpyxl as _openpyxl
                    import shutil as _shutil

                    def _parse_error_report(xlsx_path: Path) -> List[str]:
                        errs: List[str] = []
                        try:
                            wb_err = _openpyxl.load_workbook(xlsx_path, read_only=True, data_only=True)
                            ws_err = wb_err.active
                            print(f"  === GS1 Error Report: {xlsx_path} ===", flush=True)
                            for r_i, row in enumerate(ws_err.iter_rows(min_row=1, max_row=25, values_only=True), start=1):
                                if r_i == 2:
                                    continue
                                if any(row):
                                    sku_v = row[13] if len(row) > 13 else ""
                                    err_v = str(row[14] or "").strip() if len(row) > 14 else ""
                                    cat_v = row[1] if len(row) > 1 else ""
                                    nom_v = str(row[2] or "")[:45] if len(row) > 2 else ""
                                    print(f"    Row {r_i}: cat={cat_v!r} sku={sku_v!r} nom={nom_v!r} => ERR={err_v!r}", flush=True)
                                    if r_i >= 3 and err_v:
                                        errs.append(err_v)
                            wb_err.close()
                        except Exception as ex:
                            print(f"  Could not parse error report {xlsx_path}: {ex}", flush=True)
                        return errs

                    def _rebuild_gs1_xlsx(blank_template: Path, cat_code: str, ascii_oe: bool = False) -> Path:
                        spec_cur = json.loads(SPEC_JSON.read_text(encoding="utf-8"))
                        spec_cur["category_code"] = str(cat_code).strip()
                        if ascii_oe:
                            for v in spec_cur["variations"]:
                                v["name_fr"] = v["name_fr"].replace("œ", "oe").replace("Œ", "Oe")
                        SPEC_JSON.write_text(json.dumps(spec_cur, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
                        _shutil.copy2(blank_template, IMPORT_XLSX)
                        wb_b = _openpyxl.load_workbook(IMPORT_XLSX)
                        ws_b = wb_b["Liste de produits"] if "Liste de produits" in wb_b.sheetnames else wb_b.active
                        # Map columns dynamically by Row 1 header so any fresh GS1 template works
                        hdr_map = {}
                        for c_i in range(1, ws_b.max_column + 1):
                            hv = str(ws_b.cell(1, c_i).value or "").strip().lower()
                            if hv:
                                hdr_map[hv] = c_i
                        for r_c in range(3, min(ws_b.max_row + 1, 100)):
                            for c_c in range(1, ws_b.max_column + 1):
                                if ws_b.cell(r_c, c_c).value is not None:
                                    ws_b.cell(r_c, c_c).value = None
                        c_gtin = hdr_map.get("gtin", 1)
                        c_cat = hdr_map.get("code de la catégorie du produit", 2)
                        c_nom = hdr_map.get("nom produit", 3)
                        c_brand = hdr_map.get("marque principale", 4)
                        c_qty = hdr_map.get("valeur du contenu net", 11)
                        c_unit = hdr_map.get("unité de mesure du contenu net", 12)
                        c_sku = hdr_map.get("sku", 14)
                        brand_val = spec_cur.get("brand", "Pradize")
                        for idx_v, v in enumerate(spec_cur["variations"], start=3):
                            ws_b.cell(idx_v, c_gtin, None)
                            ws_b.cell(idx_v, c_cat, str(cat_code).strip())
                            ws_b.cell(idx_v, c_nom, v["name_fr"].strip())
                            ws_b.cell(idx_v, c_brand, brand_val)
                            ws_b.cell(idx_v, c_qty, 1)
                            ws_b.cell(idx_v, c_unit, "PIECE")
                            if v.get("sku"):
                                ws_b.cell(idx_v, c_sku, str(v["sku"]).strip())
                        wb_b.save(IMPORT_XLSX)
                        wb_b.close()
                        print(f"  Rebuilt {IMPORT_XLSX.name} from {blank_template.name} (cat={cat_code}, ascii_oe={ascii_oe})", flush=True)
                        return IMPORT_XLSX

                    def _lookup_dress_gpc_code() -> str | None:
                        cat_pg = ctx.new_page()
                        try:
                            cat_pg.goto("https://codeonline-gtin.gs1.fr/dashboard/product/categories", wait_until="domcontentloaded", timeout=30000)
                            time.sleep(3.0)
                            inp = cat_pg.locator("input[type='text'], input[type='search']").first
                            if inp.count() > 0:
                                inp.fill("Robes")
                                inp.press("Enter")
                                time.sleep(3.5)
                            txt = cat_pg.evaluate("() => document.body ? document.body.innerText : ''")
                            print("  GS1 categories search ('Robes'):", repr(txt[:1200]), flush=True)
                            # Find 8-digit GPC code next to Robe(s)
                            for line in txt.splitlines():
                                if "robe" in line.lower():
                                    m_c = re.search(r"\b(1000\d{4})\b", line)
                                    if m_c:
                                        return m_c.group(1)
                            m_any = re.search(r"\b(1000\d{4})\b", txt)
                            return m_any.group(1) if m_any else None
                        except Exception as ex:
                            print(f"  GPC category lookup error: {ex}", flush=True)
                            return None
                        finally:
                            try:
                                cat_pg.close()
                            except Exception:
                                pass

                    def _discover_creation_url() -> str | None:
                        # Check /dashboard home AND /dashboard/list header/sidebar for bulk-creation links
                        for check_url in ("https://codeonline-gtin.gs1.fr/dashboard", GS1_LIST_URL):
                            nav_pg.goto(check_url, wait_until="domcontentloaded", timeout=30000)
                            time.sleep(3.0)
                            dom_info = nav_pg.evaluate(
                                """() => ({
                                    url: window.location.href,
                                    body: (document.body ? document.body.innerText : '').slice(0, 1200),
                                    items: Array.from(document.querySelectorAll('a, button, [routerlink], [ng-reflect-router-link], li'))
                                        .filter(el => el.offsetParent !== null)
                                        .map(el => ({
                                            tag: el.tagName,
                                            text: (el.innerText || '').trim().replace(/\\s+/g, ' ').slice(0, 100),
                                            href: el.getAttribute('href') || '',
                                            rl: el.getAttribute('routerlink') || el.getAttribute('ng-reflect-router-link') || '',
                                            cls: (el.className || '').toString().slice(0, 80)
                                        }))
                                        .filter(x => x.text || x.href || x.rl)
                                })"""
                            )
                            print(f"  GS1 page scan ({check_url}): {json.dumps(dom_info, ensure_ascii=False)}", flush=True)
                            for it in dom_info["items"]:
                                tl = it["text"].lower()
                                link = it["href"] or it["rl"]
                                if any(k in tl for k in ("créer en masse", "création en masse", "créer plusieurs", "créer mes gtin", "créer des gtin")):
                                    if link:
                                        return link if link.startswith("http") else f"https://codeonline-gtin.gs1.fr{link}"
                        return None

                    def _upload_and_validate_on_current_wizard() -> tuple[int, int, List[str]]:
                        # Step 1: select "Tous produits (hors vins et spiritueux)" if present
                        if nav_pg.locator("label:has-text('Tous produits (hors vins et spiritueux)')").count() > 0:
                            lbl = nav_pg.locator("label:has-text('Tous produits (hors vins et spiritueux)')").first
                            if lbl.is_visible():
                                lbl.click(timeout=5000)
                                time.sleep(0.5)
                            nxt = nav_pg.locator("button:has-text('Suivant'):visible").first
                            if nxt.count() > 0:
                                nxt.click(timeout=10000)
                                time.sleep(2.5)

                        # Step 2: attach file (clear first so re-upload triggers Angular change event)
                        if nav_pg.locator("input[type='file']").count() == 0:
                            raise RuntimeError(f"No input[type=file] on {nav_pg.url}")
                        fi = nav_pg.locator("input[type='file']").first
                        try:
                            fi.set_input_files([])
                            time.sleep(0.3)
                        except Exception:
                            pass
                        fi.set_input_files(str(IMPORT_XLSX))
                        print(f"  Uploaded {IMPORT_XLSX.name} on {nav_pg.url}", flush=True)

                        # Wait up to 15s for analysis counters to appear
                        analysis_text = ""
                        for _ in range(15):
                            time.sleep(1.0)
                            analysis_text = nav_pg.evaluate("() => document.body ? document.body.innerText : ''")
                            if "produits analysés" in analysis_text.lower() or "produits valides" in analysis_text.lower():
                                break
                        print("  GS1 analysis snippet:", repr(analysis_text[:900]), flush=True)

                        m_val = re.search(r"Produits valides\s*\((\d+)\)", analysis_text)
                        m_inv = re.search(r"Produits invalides\s*\((\d+)\)", analysis_text)
                        n_valid = int(m_val.group(1)) if m_val else -1
                        n_invalid = int(m_inv.group(1)) if m_inv else -1
                        print(f"  GS1 validation result: valid={n_valid}, invalid={n_invalid}", flush=True)

                        errs: List[str] = []
                        if n_invalid > 0 or (n_valid != -1 and n_valid < len(variations)):
                            try:
                                dl_btn = nav_pg.locator(
                                    "button:has-text('Télécharger le rapport'):visible, "
                                    "a:has-text('Télécharger le rapport'):visible, "
                                    "a:has-text('téléchargeant le rapport'):visible"
                                ).first
                                with nav_pg.expect_download(timeout=15000) as err_dl:
                                    dl_btn.click(timeout=8000)
                                err_rep = BATCH_DIR / "gs1_error_report.xlsx"
                                err_dl.value.save_as(str(err_rep))
                                errs = _parse_error_report(err_rep)
                            except Exception as ex:
                                print(f"  Could not download GS1 error report: {ex}", flush=True)
                        return n_valid, n_invalid, errs

                    gtins_json_path = BATCH_DIR / "gtins.json"
                    if gtins_json_path.exists():
                        existing = json.loads(gtins_json_path.read_text(encoding="utf-8"))
                        if len(existing) == len(variations):
                            print(f"[2/2] gtins.json already has all {len(existing)} GTINs — skipping duplicate GS1 creation.", flush=True)
                            return 0

                    print(f"[2/2] Navigating to GS1 France ({GS1_LIST_URL})...", flush=True)
                    nav_pg.goto(GS1_LIST_URL, wait_until="domcontentloaded", timeout=35000)
                    time.sleep(4.5)
                    check_for_captcha_or_login(nav_pg, "GS1-dashboard")

                    page_text = nav_pg.evaluate("() => document.body ? document.body.innerText : ''")
                    if "Robe Lolita Princesse JSK Sans Manches" not in page_text:
                        # 1. Open GS1 bulk creation: "Nouveau" -> "Créer plusieurs GTIN" -> /dashboard/import/template/2
                        #    (NOTE: top-bar "Importer" goes to /import/template/1 which requires pre-existing GTINs!)
                        nav_pg.locator("button:has-text('Nouveau'):visible").first.click(timeout=15000)
                        time.sleep(1.0)
                        nav_pg.locator("li.create-many-gtin:visible, a:has-text('Créer plusieurs GTIN'):visible").first.click(timeout=10000)
                        time.sleep(2.5)
                        own_brand = nav_pg.locator("text=Des produits neufs de vos propres marques").first
                        if own_brand.count() > 0 and own_brand.is_visible():
                            own_brand.click(timeout=8000)
                            time.sleep(1.5)
                        comp = nav_pg.locator("button:has-text(\"J'ai compris\"):visible").first
                        if comp.count() > 0:
                            comp.click(timeout=8000)
                            time.sleep(2.0)

                        step1_txt = nav_pg.evaluate("() => (document.body ? document.body.innerText : '').slice(0, 1200)")
                        print(f"  GS1 bulk-create wizard ({nav_pg.url}): {step1_txt!r}", flush=True)

                        n_valid, n_invalid, errs = _upload_and_validate_on_current_wizard()

                        # Self-healing retry loop (up to 3 automatic repairs inside the SAME Chrome connection!)
                        attempt = 0
                        while (n_invalid > 0 or n_valid < len(variations)) and attempt < 3:
                            attempt += 1
                            joined_err = " | ".join(errs).lower()
                            print(f"  [Auto-repair attempt {attempt}] Errors: {joined_err!r}", flush=True)

                            if "gtin du produit à importer est manquant" in joined_err or "colonne gtin" in joined_err:
                                # We are in existing-GTIN import mode! Check /dashboard and "Nouveau" for creation mode!
                                creation_url = _discover_creation_url()
                                if creation_url:
                                    nav_pg.goto(creation_url, wait_until="domcontentloaded", timeout=30000)
                                    time.sleep(3.0)
                                    n_valid, n_invalid, errs = _upload_and_validate_on_current_wizard()
                                    continue
                                # Also check if "Nouveau" button on /dashboard/list opens a bulk-create choice
                                nav_pg.goto(GS1_LIST_URL, wait_until="domcontentloaded", timeout=30000)
                                time.sleep(3.0)
                                nouv = nav_pg.locator("button:has-text('Nouveau'):visible").first
                                if nouv.count() > 0:
                                    nouv.click(timeout=8000)
                                    time.sleep(2.0)
                                    nouv_dom = nav_pg.evaluate("() => (document.body ? document.body.innerText : '').slice(0, 1200)")
                                    print(f"  GS1 after clicking Nouveau: {nouv_dom!r}", flush=True)
                                # Also check if "Importer" modal or /dashboard/import/creation exists
                                for cand_path in (
                                    "/dashboard/import/create",
                                    "/dashboard/import/creation",
                                    "/dashboard/create/import",
                                    "/dashboard/product/import",
                                    "/dashboard/products/import",
                                ):
                                    nav_pg.goto(f"https://codeonline-gtin.gs1.fr{cand_path}", wait_until="domcontentloaded", timeout=15000)
                                    time.sleep(1.5)
                                    if "/dashboard/list" not in nav_pg.url:
                                        print(f"  Found non-list route: {nav_pg.url}", flush=True)
                                break

                            elif "catégorie" in joined_err or "gpc" in joined_err or "10001333" in joined_err:
                                new_gpc = _lookup_dress_gpc_code()
                                if new_gpc and new_gpc != str(spec.get("category_code")):
                                    print(f"  Updating GPC code {spec.get('category_code')} -> {new_gpc} and re-uploading!", flush=True)
                                    _rebuild_gs1_xlsx(Path("/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates/92-kitten-heels-closed/Modele_import_GS1__France.xlsx"), new_gpc)
                                    n_valid, n_invalid, errs = _upload_and_validate_on_current_wizard()
                                    continue
                                break

                            elif "œ" in "".join(v["name_fr"] for v in variations) and ("nom" in joined_err or "caractère" in joined_err):
                                print("  Replacing ligature 'œ' -> 'oe' and re-uploading!", flush=True)
                                _rebuild_gs1_xlsx(Path("/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates/92-kitten-heels-closed/Modele_import_GS1__France.xlsx"), str(spec.get("category_code")), ascii_oe=True)
                                n_valid, n_invalid, errs = _upload_and_validate_on_current_wizard()
                                continue

                            else:
                                # Download GS1's latest blank template via "Télécharger" link on the wizard and rebuild!
                                try:
                                    dl_tpl = nav_pg.locator("a:has-text('Télécharger'):visible, button:has-text('Télécharger'):visible").first
                                    if dl_tpl.count() > 0:
                                        with nav_pg.expect_download(timeout=20000) as tpl_dl:
                                            dl_tpl.click(timeout=8000)
                                        fresh_tpl = BATCH_DIR / "Modele_import_GS1__France_FRESH.xlsx"
                                        tpl_dl.value.save_as(str(fresh_tpl))
                                        print(f"  Downloaded GS1 fresh blank template -> {fresh_tpl}", flush=True)
                                        _rebuild_gs1_xlsx(fresh_tpl, str(spec.get("category_code")))
                                        n_valid, n_invalid, errs = _upload_and_validate_on_current_wizard()
                                        continue
                                except Exception as ex:
                                    print(f"  Fresh template auto-repair failed: {ex}", flush=True)
                                break

                        if n_invalid > 0 or n_valid < len(variations):
                            print(f"  STOPPING: GS1 still reports valid={n_valid}, invalid={n_invalid}. Errors: {errs}", flush=True)
                            return 2

                        # All rows valid! Proceed through final confirmation button(s)
                        for step_i in range(5):
                            cb = nav_pg.locator("input[type='checkbox'][name='disclaimerAccepted']")
                            if cb.count() > 0 and cb.first.is_visible() and not cb.first.is_checked():
                                cb.first.check(force=True)
                                time.sleep(0.5)

                            modal_confirm = nav_pg.locator(
                                ".modal.in button:visible, .modal.show button:visible, [role='dialog'] button:visible"
                            )
                            clicked_any = False
                            for idx in range(modal_confirm.count()):
                                b = modal_confirm.nth(idx)
                                txt = (b.inner_text() or "").strip()
                                if txt.lower() in ("oui", "valider", "confirmer", "importer", "créer", "continuer", "terminer"):
                                    if b.is_visible() and b.is_enabled():
                                        print(f"  Clicking GS1 modal button: {txt!r}", flush=True)
                                        b.click()
                                        clicked_any = True
                                        break

                            if not clicked_any:
                                confirm_btns = nav_pg.locator(
                                    "button:has-text('Créer'):visible, button:has-text('Importer'):visible, "
                                    "button:has-text('Valider'):visible, button:has-text('Confirmer'):visible, "
                                    "button:has-text('Suivant'):visible, button:has-text('Continuer'):visible, "
                                    "button:has-text('Terminer'):visible"
                                )
                                for idx in range(confirm_btns.count()):
                                    b = confirm_btns.nth(idx)
                                    txt = (b.inner_text() or "").strip()
                                    if txt.lower() in ("annuler", "retour", "non", "passer", "×"):
                                        continue
                                    if b.is_visible() and b.is_enabled():
                                        print(f"  Clicking GS1 wizard confirm button: {txt!r}", flush=True)
                                        b.click()
                                        clicked_any = True
                                        break
                            if not clicked_any:
                                break
                            time.sleep(5.0)
                            if "/dashboard/list" in nav_pg.url:
                                break

                        print("  Waiting 8s for GS1 CodeOnline to finish creating the 8 GTINs...", flush=True)
                        time.sleep(8.0)
                        nav_pg.goto(GS1_LIST_URL, wait_until="domcontentloaded", timeout=35000)
                        time.sleep(4.5)

                    print("  Triggering GS1 Excel export...", flush=True)
                    with nav_pg.expect_download(timeout=45000) as dl_info:
                        exp_loc = nav_pg.locator(
                            "button:has-text('Exporter'), a:has-text('Exporter'), [role='button']:has-text('Exporter')"
                        ).first
                        exp_loc.click(timeout=15000)
                        time.sleep(1.8)
                        sub_opts = nav_pg.locator(
                            "button:has-text('Exporter vos produits'):visible, "
                            "button:has-text('Télécharger'):visible, "
                            "button:has-text('derniers'):visible, a:has-text('derniers'):visible, "
                            "button:has-text('Excel'):visible, button:has-text('Valider'):visible"
                        )
                        for idx in range(sub_opts.count()):
                            opt = sub_opts.nth(idx)
                            if opt.is_visible():
                                try:
                                    opt.click(timeout=3000)
                                    time.sleep(1.0)
                                except Exception:
                                    pass

                    dl = dl_info.value
                    stamp = time.strftime("%d_%m_%Y")
                    export_xlsx = BATCH_DIR / f"Mes-derniers-produits-{stamp}.xlsx"
                    dl.save_as(str(export_xlsx))
                    print(f"  Saved GS1 export -> {export_xlsx}", flush=True)

                    mapped = parse_export_xlsx(export_xlsx, variations)
                    out_gtins = BATCH_DIR / "gtins.json"
                    out_gtins.write_text(json.dumps(mapped, ensure_ascii=False, indent=2), encoding="utf-8")
                    print(f"Mapped {len(mapped)}/{len(variations)} GTINs -> {out_gtins}", flush=True)
            finally:
                try:
                    nav_pg.close()
                except Exception:
                    pass
        finally:
            if opened_1688:
                try:
                    pg.close()
                except Exception:
                    pass

    except (CaptchaBlockedError, ChromeCdpUnavailableError) as e:
        print(f"BLOCKED: {e}", file=sys.stderr)
        return 42
    except Exception as e:
        print(f"CDP_CONNECT_ERROR: {e}", file=sys.stderr)
        return 3
    finally:
        try:
            pw.stop()
        except Exception:
            pass

    return 0


if __name__ == "__main__":
    sys.exit(main())
