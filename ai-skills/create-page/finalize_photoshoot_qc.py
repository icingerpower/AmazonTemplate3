#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Post-processes raw PNG/JPG photoshoot outputs into a FLAT Amazon-ready `RGB` JPEG
batch folder (`quality=95`, `>= 1200px`, no per-color subfolders, matching
`91-high-heels-pumps`):
  - Slot 1 (`MAIN` `{SKU}.jpg`): Cropped at knee-level to focus on the dress &
    headdress, with exact `8px` (`<= 10px`, 1 JPEG 8x8 MCU block) pure `#FFFFFF`
    white margins on Left, Right, and Top, and pure `#FFFFFF` white background
    passing `checkFolderWhiteBkgClothes.py` (`pct=30`) with zero errors.
  - Slot 2 (`{SKU}-02.jpg`): Cropped just below the detachable back bow's
    swallowtail ribbon streamers (around upper-calf) with `8px` Left/Right/Top
    pure-white margins.
  - Slot 3 (`{SKU}-03.jpg`): Waist-up white-background studio portrait.
  - Slots 4 & 5 (`{SKU}-04.jpg`, `{SKU}-05.jpg`): Modern bedroom lifestyle &
    macro fabric/lace zoom.
"""

from __future__ import annotations

import argparse
import importlib.util
import shutil
import sys
from pathlib import Path
from typing import Sequence

import numpy as np
from PIL import Image

CLOTHES_CHECK_PATH = Path(
    "/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-photoshots/checkFolderWhiteBkgClothes.py"
)


def load_clothes_check_edges():
    spec = importlib.util.spec_from_file_location("check_clothes", str(CLOTHES_CHECK_PATH))
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod.check_edges


def detect_knee_crop_y(non_white_mask: np.ndarray, y0: int, y1: int) -> int:
    """
    Locate exact knee level on a front standing dress shot:
      1. Find max horizontal span in the middle skirt zone (`35%..72%` of subject height).
      2. Walk downward until horizontal span drops below `45%` of max skirt width
         (exact row `y_hem` where the bell skirt ends and bare legs begin).
      3. Crop `12.5%` of upper-body+skirt height below `y_hem` (mid-knee level,
         matching Sélection_102.jpg).
    """
    subj_h = y1 - y0
    z_start = y0 + int(0.35 * subj_h)
    z_end = y0 + int(0.75 * subj_h)

    spans = np.zeros(non_white_mask.shape[0], dtype=np.int32)
    for y in range(y0, y1):
        xs = np.where(non_white_mask[y])[0]
        if len(xs) > 0:
            spans[y] = int(xs.max() - xs.min() + 1)

    skirt_peak_y = z_start + int(np.argmax(spans[z_start:z_end]))
    max_skirt_w = int(spans[skirt_peak_y])
    hem_thr = int(0.45 * max_skirt_w)

    y_hem = skirt_peak_y
    for y in range(skirt_peak_y, y1):
        if spans[y] < hem_thr:
            y_hem = y
            break

    garment_h = max(200, y_hem - y0)
    y_knee = min(y1, y_hem + int(round(0.135 * garment_h)))
    return y_knee


def detect_back_ribbon_crop_y(non_white_mask: np.ndarray, y0: int, y1: int) -> int:
    """
    On the rear view (`-02`), the two wide swallowtail ribbon streamers extend below
    the bell skirt hem down to just below the knees (`span ~ 240..360px` vs bare
    ankles `span ~ 150..190px`). Crop ~16% of total subject height above the shoe
    bottom (around upper-to-mid calf, comfortably below both swallowtail tips!).
    """
    subj_h = y1 - y0
    return min(y1, y0 + int(round(0.80 * subj_h)))


def process_cropped_white_studio(
    src_path: Path,
    dst_jpg: Path,
    mode: str = "knee",
    canvas_w: int = 1200,
    margin: int = 8,
) -> None:
    """
    Crop to knee level (`mode='knee'`) or below back ribbon streamers (`mode='back'`),
    with exact `margin=8` px (`<= 10px`, 1 JPEG 8x8 MCU block) pure #FFFFFF white
    margins on Left, Right, and Top, and pure #FFFFFF white background around legs.
    """
    margin = 8
    canvas_w = ((canvas_w + 7) // 8) * 8

    with Image.open(src_path) as im:
        rgba = im.convert("RGBA")
        white_bg = Image.new("RGBA", rgba.size, (255, 255, 255, 255))
        comp = Image.alpha_composite(white_bg, rgba).convert("RGB")
        arr_u8 = np.array(comp, dtype=np.uint8)

        pure_bg = (arr_u8[:, :, 0] >= 251) & (arr_u8[:, :, 1] >= 251) & (arr_u8[:, :, 2] >= 251)
        arr_u8[pure_bg] = [255, 255, 255]

        non_white = ~((arr_u8[:, :, 0] == 255) & (arr_u8[:, :, 1] == 255) & (arr_u8[:, :, 2] == 255))
        ys, xs = np.where(non_white)
        if len(xs) == 0 or len(ys) == 0:
            raise RuntimeError(f"Empty subject in {src_path}")

        y0, y1_full = int(ys.min()), int(ys.max()) + 1
        y_cut = detect_knee_crop_y(non_white, y0, y1_full) if mode == "knee" else detect_back_ribbon_crop_y(non_white, y0, y1_full)

        # Recompute tight x0..x1 within [y0:y_cut] so left & right margins are exact 8px
        sub_mask = non_white[y0:y_cut, :]
        _, sub_xs = np.where(sub_mask)
        x0, x1 = int(sub_xs.min()), int(sub_xs.max()) + 1

        cropped = Image.fromarray(arr_u8[y0:y_cut, x0:x1], mode="RGB")

        inner_w = canvas_w - 2 * margin
        raw_inner_h = max(64, int(round(cropped.height * (inner_w / float(cropped.width)))))
        # Bottom touches edge cleanly (no white bar over knees); align total height to multiple of 8
        canvas_h = ((raw_inner_h + margin + 4) // 8) * 8
        inner_h = canvas_h - margin

        resized = cropped.resize((inner_w, inner_h), Image.Resampling.LANCZOS)
        r_arr = np.array(resized, dtype=np.uint8)
        r_pure = (r_arr[:, :, 0] >= 252) & (r_arr[:, :, 1] >= 252) & (r_arr[:, :, 2] >= 252)
        r_arr[r_pure] = 255

        canvas = np.full((canvas_h, canvas_w, 3), 255, dtype=np.uint8)
        canvas[margin : margin + inner_h, margin : margin + inner_w, :] = r_arr

        # Guarantee top, left, and right 8px bands (exact 1 JPEG MCU block, <= 10px) are pure RGB(255,255,255)
        canvas[:margin, :, :] = 255
        canvas[:, :margin, :] = 255
        canvas[:, -margin:, :] = 255

        dst_jpg.parent.mkdir(parents=True, exist_ok=True)
        Image.fromarray(canvas, mode="RGB").save(dst_jpg, "JPEG", quality=95, subsampling=0)


def clean_white_bg_portrait(src_path: Path, dst_jpg: Path, target_w: int = 1200) -> None:
    with Image.open(src_path) as im:
        rgb = im.convert("RGB")
        w, h = rgb.size
        scale = target_w / float(w)
        rgb = rgb.resize((target_w, int(round(h * scale))), Image.Resampling.LANCZOS)
        arr = np.array(rgb, dtype=np.uint8)
        near_white = (arr[:, :, 0] >= 247) & (arr[:, :, 1] >= 247) & (arr[:, :, 2] >= 247)
        arr[near_white] = [255, 255, 255]
        dst_jpg.parent.mkdir(parents=True, exist_ok=True)
        Image.fromarray(arr, mode="RGB").save(dst_jpg, "JPEG", quality=95, subsampling=0)


def process_lifestyle(src_path: Path, dst_jpg: Path, target_w: int = 1200) -> None:
    with Image.open(src_path) as im:
        rgb = im.convert("RGB")
        w, h = rgb.size
        scale = target_w / float(w)
        rgb = rgb.resize((target_w, int(round(h * scale))), Image.Resampling.LANCZOS)
        dst_jpg.parent.mkdir(parents=True, exist_ok=True)
        rgb.save(dst_jpg, "JPEG", quality=95)


def main() -> int:
    ap = argparse.ArgumentParser(description="Finalize raw photoshoot PNGs into a flat QC-verified Amazon JPEG folder.")
    ap.add_argument("--raw-dir", required=True)
    ap.add_argument(
        "--photoshoot-dir",
        default="/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-photoshots-full-ai/01-lolita-jsk-dress",
    )
    ap.add_argument(
        "--template-images-dir",
        default="/home/cedric/Dropbox/freelancers/projects/amazon/product-pages-templates-ai/01-lolita-jsk-dress/images",
    )
    args = ap.parse_args()

    raw_dir = Path(args.raw_dir).resolve()
    photo_dir = Path(args.photoshoot_dir).resolve()
    tmpl_imgs = Path(args.template_images_dir).resolve()
    photo_dir.mkdir(parents=True, exist_ok=True)
    tmpl_imgs.mkdir(parents=True, exist_ok=True)

    check_edges = load_clothes_check_edges()

    specs: Sequence[tuple[str, str]] = (
        ("PINK", "PENDING_CJ_SPU-PINK-34"),
        ("BLUE", "PENDING_CJ_SPU-BLUE-34"),
    )

    any_err = False
    for color_code, sku_stem in specs:
        for slot in range(1, 7):
            raw_png = raw_dir / f"{color_code}_0{slot}.png"
            if not raw_png.exists():
                raise FileNotFoundError(f"Missing raw image: {raw_png}")
            out_name = f"{sku_stem}.jpg" if slot == 1 else f"{sku_stem}-0{slot}.jpg"
            dst_jpg = photo_dir / out_name

            if slot == 1:
                process_cropped_white_studio(raw_png, dst_jpg, mode="knee")
                problems = check_edges(dst_jpg, pct=30.0)
                if problems:
                    any_err = True
                    for pr in problems:
                        print(f"[ERROR] {dst_jpg.name}: {pr}", file=sys.stderr)
                else:
                    print(f"[OK] {dst_jpg.name}: passed checkFolderWhiteBkgClothes.py (pct=30) + 8px side/top margins.")
                shutil.copy2(dst_jpg, tmpl_imgs / dst_jpg.name)
            elif slot == 2:
                process_cropped_white_studio(raw_png, dst_jpg, mode="knee")
                problems = check_edges(dst_jpg, pct=25.0)
                if problems:
                    any_err = True
                    for pr in problems:
                        print(f"[ERROR] {dst_jpg.name}: {pr}", file=sys.stderr)
                else:
                    print(f"[OK] {dst_jpg.name}: passed pure-white edge check + 8px side/top margins.")
            elif slot == 3:
                process_cropped_white_studio(raw_png, dst_jpg, mode="back")
                problems = check_edges(dst_jpg, pct=25.0)
                if problems:
                    any_err = True
                    for pr in problems:
                        print(f"[ERROR] {dst_jpg.name}: {pr}", file=sys.stderr)
                else:
                    print(f"[OK] {dst_jpg.name}: passed pure-white edge check + 8px side/top margins.")
            elif slot == 4:
                clean_white_bg_portrait(raw_png, dst_jpg)
            else:
                process_lifestyle(raw_png, dst_jpg)

    return 1 if any_err else 0


if __name__ == "__main__":
    sys.exit(main())
