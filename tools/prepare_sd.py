#!/usr/bin/env python3
"""
Helper tool to prepare Jay Chou album folders and 34x34 pixel-art cover.raw files
for the Cardputer-Adv 3D Vinyl Record Player microSD card.

Usage:
  python3 tools/prepare_sd.py --sd /Volumes/YOUR_SD_NAME \
      "~/Downloads/2001-09-14 范特西" \
      "~/Downloads/2004-08-03 七里香"
"""
import argparse
import os
import shutil
import struct
from pathlib import Path
from PIL import Image, ImageEnhance


def rgb_to_swapped565(r: int, g: int, b: int) -> int:
    c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
    swapped = ((c >> 8) & 0xFF) | ((c & 0xFF) << 8)
    return 0x0100 if swapped == 0 else swapped


def convert_cover_to_raw(img_path: Path, out_raw: Path) -> None:
    im = Image.open(img_path).convert("RGB")
    # Center-crop to square
    w, h = im.size
    side = min(w, h)
    left = (w - side) // 2
    top = (h - side) // 2
    im = im.crop((left, top, left + side, top + side))
    # Resize cleanly to 34x34 and slightly boost saturation for TFT vibrancy
    im = im.resize((34, 34), Image.Resampling.LANCZOS)
    im = ImageEnhance.Color(im).enhance(1.18)

    # Extract vibrant accent color & moody background color
    pixels = list(im.getdata())
    best_accent = (245, 158, 11)
    best_score = -1.0
    r_sum = g_sum = b_sum = 0
    for r, g, b in pixels:
        r_sum += r
        g_sum += g
        b_sum += b
        mx, mn = max(r, g, b), min(r, g, b)
        sat = (mx - mn) / (mx + 1.0)
        lum = mx / 255.0
        score = sat * (0.4 + 0.6 * lum) if 0.25 < lum < 0.95 else 0.0
        if score > best_score:
            best_score = score
            best_accent = (r, g, b)

    n = len(pixels)
    bg_top = (
        max(14, min(90, int((r_sum / n) * 0.45))),
        max(14, min(90, int((g_sum / n) * 0.45))),
        max(18, min(95, int((b_sum / n) * 0.45))),
    )

    with open(out_raw, "wb") as f:
        for r, g, b in pixels:
            f.write(struct.pack("<H", rgb_to_swapped565(r, g, b)))
        f.write(bytes([*best_accent, *bg_top]))
    print(f"  [cover] {img_path.name} -> cover.raw (accent={best_accent}, bg={bg_top})")


def main():
    parser = argparse.ArgumentParser(description="Prepare albums for Cardputer-Adv 3D Vinyl Player")
    parser.add_argument("--sd", required=True, help="Mounted SD card root path, e.g. /Volumes/CARDPUTER")
    parser.add_argument("albums", nargs="+", help="Album folder paths to copy")
    args = parser.parse_args()

    music_root = Path(args.sd) / "music"
    music_root.mkdir(parents=True, exist_ok=True)

    audio_exts = {".flac", ".mp3", ".wav"}
    img_exts = {".jpg", ".jpeg", ".png", ".bmp"}

    for alb_str in args.albums:
        src = Path(alb_str)
        if not src.is_dir():
            print(f"[skip] Not a directory: {src}")
            continue
        dst = music_root / src.name
        dst.mkdir(parents=True, exist_ok=True)
        print(f"=== Syncing {src.name} -> {dst} ===")

        cover_candidate = None
        for item in sorted(src.iterdir()):
            if item.name.startswith(".") or not item.is_file():
                continue
            ext = item.suffix.lower()
            if ext in audio_exts:
                target = dst / item.name
                if not target.exists() or target.stat().st_size != item.stat().st_size:
                    shutil.copy2(item, target)
                    print(f"  [audio] {item.name}")
                else:
                    print(f"  [exists] {item.name}")
            elif ext in img_exts and cover_candidate is None:
                cover_candidate = item

        if cover_candidate:
            convert_cover_to_raw(cover_candidate, dst / "cover.raw")
        else:
            print("  [info] No cover image found -> Cardputer will use built-in Jay Chou pixel cover!")


if __name__ == "__main__":
    main()
