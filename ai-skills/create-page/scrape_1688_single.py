#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Scrape a single 1688 offer page + its supplier `contactinfo.htm` page via the
user's logged-in Chrome browser (CDP), and download all high-resolution 1688
reference images (gallery + per-color SKU images + description size-chart images).

Strictly rate-limited (>= 6.8s between navigations) and halts immediately (exit
code 42) if 1688 displays a login or verification challenge.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
import time
import urllib.parse
from pathlib import Path
from typing import Dict, List, Optional

import requests

from chrome_cdp import CaptchaBlockedError, ChromeCdpUnavailableError, attach_user_chrome, check_for_captcha_or_login

MIN_NAV_DELAY_S = 6.8


def normalize_1688_url(url: str) -> str:
    parsed = urllib.parse.urlparse(url.strip())
    return f"{parsed.scheme or 'https'}://{parsed.netloc}{parsed.path}"


def extract_offer_payload(page) -> dict:
    check_for_captcha_or_login(page, "1688-offer")
    return page.evaluate(
        """() => {
            let rootData = null;
            try {
                rootData = window.context && window.context.result && window.context.result.data;
            } catch (e) {}

            let dataJson = {};
            try {
                dataJson = (rootData && rootData.Root && rootData.Root.fields && rootData.Root.fields.dataJson) || {};
            } catch (e) {}

            const skuModel = dataJson.skuModel || {};
            const tempModel = dataJson.tempModel || {};

            let productAttributes = [];
            try {
                productAttributes = rootData.productAttributes.fields.featureAttributes || [];
            } catch (e) {}

            let packInfo = {};
            try {
                packInfo = rootData.productPackInfo.fields || {};
            } catch (e) {}

            let galleryImages = [];
            try {
                galleryImages = rootData.gallery.fields.offerImgList || dataJson.images || [];
            } catch (e) {}

            // Collect supplier shop link / contactinfo link if present in DOM
            let shopHref = '';
            const links = Array.from(document.querySelectorAll('a[href*=".1688.com"]'));
            for (const a of links) {
                const h = a.href || '';
                if (h.includes('contactinfo.htm')) {
                    shopHref = h;
                    break;
                }
                if (!shopHref && /https?:\\/\\/(?!detail\\.|www\\.|s\\.|work\\.|login\\.|sec\\.)[a-z0-9-]+\\.1688\\.com/i.test(h)) {
                    shopHref = h;
                }
            }

            // Collect description images & visible text (often contains garment size chart cm!)
            const descImgs = Array.from(document.querySelectorAll('#detailContentContainer img, .detail-desc-module img, .content-detail img'))
                .map(img => img.getAttribute('data-lazyload-src') || img.getAttribute('src') || '')
                .filter(u => u && u.startsWith('http'));

            const bodyText = document.body ? document.body.innerText : '';

            return {
                status: rootData ? 'OK' : 'NO_ROOT_DATA',
                url: window.location.href,
                pageTitle: document.title || '',
                offerTitle: tempModel.offerTitle || document.title || '',
                offerId: tempModel.offerId || dataJson.offerId || null,
                companyName: tempModel.companyName || dataJson.companyName || '',
                sellerUserId: tempModel.sellerUserId || '',
                winportAddress: tempModel.winportAddress || dataJson.winportAddress || '',
                shopHref,
                skuProps: skuModel.skuProps || [],
                skuInfoMap: skuModel.skuInfoMap || {},
                productAttributes: productAttributes.map(a => ({
                    name: a.name,
                    value: a.value,
                    values: a.values
                })),
                packInfo: {
                    unitWeight: packInfo.unitWeight,
                    pieceWeightScale: packInfo.pieceWeightScaleInfo,
                    pkgSize: packInfo.pkgSize || null
                },
                galleryImages: Array.isArray(galleryImages) ? galleryImages : [],
                descriptionImages: descImgs.slice(0, 30),
                bodyExcerpt: bodyText.slice(0, 6000)
            };
        }"""
    )


def resolve_contact_url(offer_data: dict) -> Optional[str]:
    for cand in (offer_data.get("shopHref", ""), offer_data.get("winportAddress", "")):
        if not cand:
            continue
        if not cand.startswith("http"):
            cand = "https://" + cand.lstrip("/")
        m = re.match(r"^(https?://[a-z0-9-]+\.1688\.com)", cand, re.I)
        if m:
            host = m.group(1)
            if not any(x in host.lower() for x in ("detail.1688", "www.1688", "login.1688", "sec.1688")):
                return f"{host}/page/contactinfo.htm"
    return None


def extract_contact_payload(page) -> dict:
    check_for_captcha_or_login(page, "1688-contactinfo")
    return page.evaluate(
        """() => {
            const text = document.body ? document.body.innerText : '';
            const lines = text.split(/\\n+/).map(s => s.trim()).filter(Boolean);
            const kv = {};
            for (let i = 0; i < lines.length; i++) {
                const ln = lines[i];
                for (const key of ['公司名称', '企业名称', '电话', '移动电话', '手机', '传真', '地址', '经营地址', '所在地区']) {
                    if (ln.startsWith(key)) {
                        const rest = ln.slice(key.length).replace(/^[:：\\s]+/, '').trim();
                        kv[key] = rest || (lines[i + 1] || '');
                    }
                }
            }
            return {
                contactUrl: window.location.href,
                parsedFields: kv,
                rawText: text.slice(0, 4000)
            };
        }"""
    )


def clean_img_url(u: str) -> str:
    if not u:
        return ""
    if u.startswith("//"):
        u = "https:" + u
    # Strip thumbnail suffix like .jpg_sum.jpg or .300x300.jpg if present
    u = re.sub(r"(\.(?:jpg|jpeg|png))_.*$", r"\1", u, flags=re.I)
    u = re.sub(r"\.\d+x\d+(\.(?:jpg|jpeg|png))$", r"\1", u, flags=re.I)
    return u


def download_images(urls: List[str], out_dir: Path, prefix: str) -> List[str]:
    out_dir.mkdir(parents=True, exist_ok=True)
    saved: List[str] = []
    sess = requests.Session()
    sess.headers.update({
        "User-Agent": "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/136.0.0.0 Safari/537.36",
        "Referer": "https://detail.1688.com/",
    })
    seen = set()
    idx = 1
    for raw in urls:
        u = clean_img_url(raw)
        if not u or u in seen:
            continue
        seen.add(u)
        ext = ".png" if u.lower().endswith(".png") else ".jpg"
        dst = out_dir / f"{prefix}_{idx:02d}{ext}"
        try:
            r = sess.get(u, timeout=25)
            if r.status_code == 200 and len(r.content) > 2048:
                dst.write_bytes(r.content)
                saved.append(str(dst))
                idx += 1
        except Exception as e:
            print(f"  [warn] failed downloading {u}: {e}", file=sys.stderr)
    return saved


def main() -> int:
    ap = argparse.ArgumentParser(description="Scrape a single 1688 offer + manufacturer contact via Chrome CDP.")
    ap.add_argument("--url", required=True, help="1688 offer URL (https://detail.1688.com/offer/XXXX.html)")
    ap.add_argument("--out-dir", required=True, help="Output directory for offer_data.json and raw_1688/ images")
    ap.add_argument("--colors", nargs="*", default=[], help="Optional exact 1688 color strings to filter/highlight")
    ap.add_argument("--cdp", default=None, help="Optional explicit CDP endpoint")
    args = ap.parse_args()

    norm_url = normalize_1688_url(args.url)
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    raw_img_dir = out_dir / "raw_1688"

    try:
        with attach_user_chrome(args.cdp) as (_, ctx):
            # Reuse existing tab if already on this exact offer, else open one dedicated tab
            target_page = None
            opened_new_tab = False
            for pg in ctx.pages:
                if norm_url in (pg.url or ""):
                    target_page = pg
                    break
            if target_page is None:
                target_page = ctx.new_page()
                opened_new_tab = True
                print(f"Navigating to {norm_url} ...")
                target_page.goto(norm_url, wait_until="domcontentloaded", timeout=35000)

            time.sleep(2.5)
            # Scroll gently so lazy description / size-chart images populate
            target_page.evaluate("window.scrollBy(0, 1200)")
            time.sleep(1.5)
            target_page.evaluate("window.scrollTo(0, 0)")
            time.sleep(0.8)

            offer_data = extract_offer_payload(target_page)
            if offer_data.get("status") != "OK":
                time.sleep(2.5)
                offer_data = extract_offer_payload(target_page)

            contact_url = resolve_contact_url(offer_data)
            contact_data: Dict = {}
            if contact_url:
                print(f"Waiting {MIN_NAV_DELAY_S}s before opening manufacturer contact page: {contact_url}")
                time.sleep(MIN_NAV_DELAY_S)
                target_page.goto(contact_url, wait_until="domcontentloaded", timeout=30000)
                time.sleep(2.2)
                contact_data = extract_contact_payload(target_page)

            if opened_new_tab:
                try:
                    target_page.close()
                except Exception:
                    pass

    except CaptchaBlockedError as e:
        print(f"\nBLOCKED: {e}", file=sys.stderr)
        return 42
    except ChromeCdpUnavailableError as e:
        print(f"\nCDP UNAVAILABLE:\n{e}", file=sys.stderr)
        return 3

    # Organize SKU table and download images
    gallery_saved = download_images(offer_data.get("galleryImages", []), raw_img_dir, "gallery")
    desc_saved = download_images(offer_data.get("descriptionImages", []), raw_img_dir, "desc")

    color_images: Dict[str, List[str]] = {}
    for prop in offer_data.get("skuProps", []):
        for val in prop.get("value", []):
            name = val.get("name", "")
            img_u = val.get("imageUrl", "")
            if img_u and (not args.colors or name in args.colors):
                safe_slug = re.sub(r"[^A-Za-z0-9_\u4e00-\u9fff-]+", "_", name)[:40]
                color_images[name] = download_images([img_u], raw_img_dir, f"color_{safe_slug}")

    result = {
        "scraped_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "offer": offer_data,
        "manufacturer_contact": contact_data,
        "downloaded_images": {
            "gallery": gallery_saved,
            "description": desc_saved,
            "colors": color_images,
        },
    }
    json_path = out_dir / "offer_1688.json"
    json_path.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"Saved 1688 offer data -> {json_path}")
    print(f"  Title:   {offer_data.get('offerTitle')}")
    print(f"  Company: {offer_data.get('companyName')}")
    print(f"  Gallery images downloaded: {len(gallery_saved)} | Color images: {len(color_images)} | Desc images: {len(desc_saved)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
