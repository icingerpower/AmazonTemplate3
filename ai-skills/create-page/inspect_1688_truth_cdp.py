#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Extracts 100% of the real product description (`商品详情`) images, shadow-DOM
images, `detailUrl` JSONP/HTML images, and buyer review (`商品评价`) images from
`https://detail.1688.com/offer/1062483623341.html` via the user's Chrome CDP
session so we never invent any unseen accessory detail.
"""

from __future__ import annotations

import json
import re
import sys
import time
from pathlib import Path
from typing import List

import requests

from chrome_cdp import CaptchaBlockedError, ChromeCdpUnavailableError, attach_user_chrome, check_for_captcha_or_login

OFFER_URL = "https://detail.1688.com/offer/1062483623341.html"
OUT_DIR = Path("/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/01-lolita-jsk-dress/1688_data/desc_truth")


def clean_url(u: str) -> str:
    if not u:
        return ""
    if u.startswith("//"):
        u = "https:" + u
    u = re.sub(r"(\.(?:jpg|jpeg|png|webp))_.*$", r"\1", u, flags=re.I)
    u = re.sub(r"\.\d+x\d+(\.(?:jpg|jpeg|png|webp))$", r"\1", u, flags=re.I)
    return u


def download_all(urls: List[str], prefix: str) -> List[str]:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    sess = requests.Session()
    sess.headers.update({
        "User-Agent": "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/136.0.0.0 Safari/537.36",
        "Referer": "https://detail.1688.com/",
    })
    saved: List[str] = []
    seen = set()
    idx = 1
    for raw in urls:
        u = clean_url(raw)
        if not u or not u.startswith("http") or u in seen:
            continue
        if any(skip in u for skip in ("tps-", "avatar", "icon", "logo", "1688-favicon", "lazyload")):
            continue
        seen.add(u)
        ext = ".png" if ".png" in u.lower() else ".jpg"
        dst = OUT_DIR / f"{prefix}_{idx:02d}{ext}"
        try:
            r = sess.get(u, timeout=20)
            if r.status_code == 200 and len(r.content) > 8000:
                dst.write_bytes(r.content)
                saved.append(str(dst))
                idx += 1
        except Exception:
            pass
    return saved


def main() -> int:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    try:
        with attach_user_chrome() as (_, ctx):
            target_page = None
            opened_new = False
            for pg in ctx.pages:
                if "1062483623341" in (pg.url or ""):
                    target_page = pg
                    break
            if target_page is None:
                target_page = ctx.new_page()
                opened_new = True
                target_page.goto(OFFER_URL, wait_until="domcontentloaded", timeout=35000)
                time.sleep(3.0)

            check_for_captcha_or_login(target_page, "1688-offer")

            # Scroll progressively down the page to trigger lazy loading of 商品详情 and 商品评价
            for y in (800, 1600, 2500, 3600, 4800, 6200, 8000):
                target_page.evaluate(f"window.scrollTo(0, {y})")
                time.sleep(0.8)

            payload = target_page.evaluate(
                """() => {
                    const collectImgs = (root) => {
                        let urls = [];
                        if (!root) return urls;
                        const els = root.querySelectorAll ? root.querySelectorAll('img, [style*="background-image"]') : [];
                        for (const el of els) {
                            for (const attr of ['src', 'data-lazyload-src', 'data-src', 'data-ks-lazyload']) {
                                const v = el.getAttribute && el.getAttribute(attr);
                                if (v) urls.push(v);
                            }
                            const st = el.getAttribute && el.getAttribute('style');
                            if (st && st.includes('url(')) {
                                const m = st.match(/url\\(["']?([^"')]+)["']?\\)/);
                                if (m) urls.push(m[1]);
                            }
                        }
                        const all = root.querySelectorAll ? root.querySelectorAll('*') : [];
                        for (const node of all) {
                            if (node.shadowRoot) {
                                urls = urls.concat(collectImgs(node.shadowRoot));
                            }
                        }
                        return urls;
                    };

                    const domImgs = collectImgs(document);

                    // Extract detailUrl or any alicdn image URLs from window.context / scripts
                    let rawJsonStr = '';
                    try {
                        rawJsonStr = JSON.stringify(window.context || window.__INIT_DATA || {});
                    } catch (e) {}

                    const htmlStr = document.documentElement.innerHTML || '';
                    const combined = rawJsonStr + '\\n' + htmlStr;
                    const detailUrls = Array.from(new Set(
                        (combined.match(/https?:\\/\\/[^"'\\s\\\\]+(?:offerdetail|detail_desc|itemcdn|dsc\\.taobaocdn|h5api)[^"'\\s\\\\]*/gi) || [])
                    ));
                    const alicdnImgs = Array.from(new Set(
                        (combined.match(/https?:\\/\\/cbu01\\.alicdn\\.com\\/img\\/ibank\\/[^"'\\s\\\\)]+/gi) || [])
                    ));

                    return {
                        domImgs: Array.from(new Set(domImgs)),
                        detailUrls,
                        alicdnImgs,
                        text: document.body ? document.body.innerText.slice(0, 15000) : ''
                    };
                }"""
            )

            # Also fetch detailUrls inside browser context if any exist
            extra_desc_imgs: List[str] = []
            for d_url in payload.get("detailUrls", [])[:5]:
                try:
                    txt = target_page.evaluate(
                        """async (u) => {
                            try {
                                const r = await fetch(u, { credentials: 'include' });
                                return await r.text();
                            } catch (e) { return ''; }
                        }""",
                        d_url,
                    )
                    if txt:
                        found = re.findall(r"https?://[^\"'\\s<>]+?\.(?:jpg|jpeg|png|webp)", txt, flags=re.I)
                        extra_desc_imgs.extend(found)
                except Exception:
                    pass

            if opened_new:
                try:
                    target_page.close()
                except Exception:
                    pass

    except (CaptchaBlockedError, ChromeCdpUnavailableError) as e:
        print(f"CDP_BLOCKED: {e}", file=sys.stderr)
        return 42
    except Exception as e:
        print(f"CDP_ERROR: {e}", file=sys.stderr)
        return 3

    all_candidates = payload.get("domImgs", []) + extra_desc_imgs + payload.get("alicdnImgs", [])
    saved = download_all(all_candidates, "truth")
    (OUT_DIR / "truth_meta.json").write_text(
        json.dumps(
            {
                "detailUrls": payload.get("detailUrls", []),
                "domImgsCount": len(payload.get("domImgs", [])),
                "alicdnImgsCount": len(payload.get("alicdnImgs", [])),
                "extraDescCount": len(extra_desc_imgs),
                "savedFiles": saved,
                "pageText": payload.get("text", ""),
            },
            ensure_ascii=False,
            indent=2,
        ),
        encoding="utf-8",
    )
    print(f"Saved {len(saved)} truth images -> {OUT_DIR}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
