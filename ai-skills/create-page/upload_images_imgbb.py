#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Resolve public HTTPS URLs for generated product images, supporting both:
  1. `--mode imgbb` (one-shot exceptional products): uploads `.jpg` files via
     the configured `Imgbb/apiKey` in keyring / `settings.ini` (never printing
     the API key) and caches the returned `https://i.ibb.co/...` URLs.
  2. `--mode icinger` (standard multi-product batches): maps `.jpg` files to
     `https://icinger.fr/cedricteam/images/<batch_folder>/<filename>`.
"""

from __future__ import annotations

import argparse
import base64
import configparser
import hashlib
import json
import os
import sys
from pathlib import Path
from typing import Dict

import requests

sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-scripts")
from spapi_auth import DEFAULT_SETTINGS_INI, get_keyring_secret


def load_imgbb_key(settings_ini: str = DEFAULT_SETTINGS_INI) -> str:
    key = get_keyring_secret("Imgbb/apiKey")
    if key:
        return key.strip()
    cp = configparser.RawConfigParser()
    if os.path.exists(settings_ini):
        cp.read(settings_ini, encoding="utf-8")
        for sec in cp.sections():
            if sec.lower() == "imgbb":
                for k, v in cp.items(sec):
                    if k.lower() == "apikey" and v.strip():
                        return v.strip()
    raise RuntimeError("Missing Imgbb/apiKey in keyring and settings.ini")


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def upload_one_imgbb(img_path: Path, api_key: str) -> str:
    b64 = base64.b64encode(img_path.read_bytes()).decode("ascii")
    resp = requests.post(
        "https://api.imgbb.com/1/upload",
        params={"key": api_key},
        data={"image": b64, "name": img_path.stem},
        timeout=45,
    )
    if resp.status_code != 200:
        raise RuntimeError(f"imgBB upload HTTP {resp.status_code} for {img_path.name}: {resp.text[:200]}")
    data = resp.json().get("data", {})
    url = data.get("url") or data.get("display_url")
    if not url:
        raise RuntimeError(f"imgBB response missing data.url for {img_path.name}")
    return url


def main() -> int:
    ap = argparse.ArgumentParser(description="Publish or map product image URLs (imgbb or icinger.fr).")
    ap.add_argument("--images-dir", required=True, help="Directory (or parent of color subfolders) containing .jpg images")
    ap.add_argument("--out-json", required=True, help="Path to image_urls.json manifest")
    ap.add_argument("--mode", choices=["imgbb", "icinger"], default="imgbb")
    ap.add_argument("--icinger-base-url", default="https://icinger.fr/cedricteam/images/")
    args = ap.parse_args()

    root = Path(args.images_dir).resolve()
    jpgs = sorted(p for p in root.rglob("*.jpg") if p.is_file())
    if not jpgs:
        print(f"No .jpg files found under {root}", file=sys.stderr)
        return 1

    out_path = Path(args.out_json).resolve()
    cache: Dict[str, dict] = {}
    if out_path.exists():
        try:
            cache = json.loads(out_path.read_text(encoding="utf-8"))
        except Exception:
            cache = {}

    api_key = load_imgbb_key() if args.mode == "imgbb" else ""
    base_url = args.icinger_base_url.rstrip("/") + "/"

    for p in jpgs:
        digest = sha256_file(p)
        prev = cache.get(p.name)
        if prev and prev.get("sha256") == digest and prev.get("mode") == args.mode and prev.get("url"):
            print(f"  [cached] {p.name} -> {prev['url']}")
            continue

        if args.mode == "icinger":
            url = base_url + p.name
        else:
            url = upload_one_imgbb(p, api_key)
        cache[p.name] = {
            "url": url,
            "sha256": digest,
            "mode": args.mode,
            "local_path": str(p),
        }
        out_path.write_text(json.dumps(cache, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"  [{args.mode}] {p.name} -> {url}")

    print(f"Saved {len(cache)} image URL entries -> {out_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
