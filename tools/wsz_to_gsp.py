#!/usr/bin/env python3
"""Convert Winamp .wsz skins into ESP-GSP QOI skin packages for /sdcard/skin/.

For each .wsz file, creates gsp_skins/<name>/:
  - player.qoi  (275x116 RGB24 QOI, opaque)
  - pl.qoi      (275x116 RGB24 QOI, opaque)
  - skin.txt    (key=hex colors from pledit.txt and viscolor.txt)

Also creates opaque placeholder images in scenes/assets/ for ESP-GSP build.
"""

import io
import os
import re
import struct
import sys
import zipfile
from pathlib import Path
from PIL import Image

W, H = 275, 116


def encode_qoi_rgb(img: Image.Image) -> bytes:
    """Pure-Python QOI encoder for RGB24 (channels=3, colorspace=0)."""
    rgb = img.convert("RGB")
    w, h = rgb.size
    pixels = rgb.tobytes()
    out = bytearray()
    out += b"qoif"
    out += struct.pack(">IIBB", w, h, 3, 0)

    index = [(0, 0, 0, 0)] * 64
    pr, pg, pb, pa = 0, 0, 0, 255
    run = 0
    total = w * h
    for i in range(total):
        off = i * 3
        r, g, b = pixels[off], pixels[off + 1], pixels[off + 2]
        a = 255
        if r == pr and g == pg and b == pb and a == pa:
            run += 1
            if run == 62 or i == total - 1:
                out.append(0xC0 | (run - 1))
                run = 0
            continue
        if run > 0:
            out.append(0xC0 | (run - 1))
            run = 0

        idx = (r * 3 + g * 5 + b * 7 + a * 11) & 63
        if index[idx] == (r, g, b, a):
            out.append(idx)
        else:
            index[idx] = (r, g, b, a)
            vr = (r - pr + 128) % 256 - 128
            vg = (g - pg + 128) % 256 - 128
            vb = (b - pb + 128) % 256 - 128
            vg_r = vr - vg
            vg_b = vb - vg
            if -2 <= vr <= 1 and -2 <= vg <= 1 and -2 <= vb <= 1:
                out.append(0x40 | ((vr + 2) << 4) | ((vg + 2) << 2) | (vb + 2))
            elif -32 <= vg <= 31 and -8 <= vg_r <= 7 and -8 <= vg_b <= 7:
                out.append(0x80 | (vg + 32))
                out.append(((vg_r + 8) << 4) | (vg_b + 8))
            else:
                out.append(0xFE)
                out.append(r)
                out.append(g)
                out.append(b)
        pr, pg, pb, pa = r, g, b, a

    out += b"\x00\x00\x00\x00\x00\x00\x00\x01"
    return bytes(out)


def find_member(zf: zipfile.ZipFile, name: str):
    target = name.lower()
    for info in zf.infolist():
        if os.path.basename(info.filename).lower() == target:
            return info
    return None


def load_bmp(zf: zipfile.ZipFile, name: str):
    info = find_member(zf, name)
    if info is None:
        return None
    try:
        return Image.open(io.BytesIO(zf.read(info))).convert("RGB")
    except Exception:
        return None


def load_text(zf: zipfile.ZipFile, name: str) -> str:
    info = find_member(zf, name)
    if info is None:
        return ""
    return zf.read(info).decode("latin1", errors="ignore")


def parse_hex_color(val: str, default: int) -> int:
    m = re.search(r"#?([0-9a-fA-F]{6})", val)
    return int(m.group(1), 16) if m else default


def parse_pledit_txt(text: str):
    colors = {
        "normal": 0x00FF00,
        "current": 0xFFFFFF,
        "normalbg": 0x000000,
        "selectedbg": 0x0000C6,
    }
    for line in text.splitlines():
        if "=" not in line:
            continue
        k, v = line.split("=", 1)
        k = k.strip().lower()
        if k in colors:
            colors[k] = parse_hex_color(v, colors[k])
    return colors


def parse_viscolor_txt(text: str) -> int:
    rows = []
    for line in text.splitlines():
        m = re.match(r"\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)", line)
        if m:
            r, g, b = int(m.group(1)), int(m.group(2)), int(m.group(3))
            rows.append((r << 16) | (g << 8) | b)
    if len(rows) > 12:
        return rows[12]
    if len(rows) > 2:
        return rows[2]
    return 0x00FF55


def paste_crop(dst: Image.Image, src: Image.Image, sx, sy, sw, sh, dx, dy):
    if src is None:
        return
    if sx + sw > src.width or sy + sh > src.height:
        return
    dst.paste(src.crop((sx, sy, sx + sw, sy + sh)), (dx, dy))


def build_player_image(zf: zipfile.ZipFile) -> Image.Image:
    main_img = load_bmp(zf, "main.bmp")
    if main_img is None:
        img = Image.new("RGB", (W, H), (24, 28, 36))
    else:
        img = Image.new("RGB", (W, H), (0, 0, 0))
        img.paste(main_img.crop((0, 0, min(W, main_img.width), min(H, main_img.height))), (0, 0))

    titlebar = load_bmp(zf, "titlebar.bmp")
    paste_crop(img, titlebar, 27, 0, 275, 14, 0, 0)

    cbuttons = load_bmp(zf, "cbuttons.bmp")
    paste_crop(img, cbuttons, 0, 0, 23, 18, 16, 88)
    paste_crop(img, cbuttons, 23, 0, 23, 18, 39, 88)
    paste_crop(img, cbuttons, 46, 0, 23, 18, 62, 88)
    paste_crop(img, cbuttons, 69, 0, 23, 18, 85, 88)
    paste_crop(img, cbuttons, 92, 0, 22, 18, 108, 88)
    paste_crop(img, cbuttons, 114, 0, 22, 16, 136, 89)

    monoster = load_bmp(zf, "monoster.bmp")
    paste_crop(img, monoster, 0, 0, 29, 12, 239, 41)
    paste_crop(img, monoster, 29, 12, 27, 12, 212, 41)

    shufrep = load_bmp(zf, "shufrep.bmp")
    paste_crop(img, shufrep, 0, 0, 28, 15, 210, 89)
    paste_crop(img, shufrep, 28, 0, 47, 15, 164, 89)
    return img


def build_pl_image(zf: zipfile.ZipFile, normal_bg: int) -> Image.Image:
    r = (normal_bg >> 16) & 0xFF
    g = (normal_bg >> 8) & 0xFF
    b = normal_bg & 0xFF
    img = Image.new("RGB", (W, H), (r, g, b))
    pledit = load_bmp(zf, "pledit.bmp")
    if pledit is None:
        return img

    paste_crop(img, pledit, 0, 0, 25, 20, 0, 0)
    for x in range(25, 250, 25):
        paste_crop(img, pledit, 127, 0, min(25, 250 - x), 20, x, 0)
    paste_crop(img, pledit, 26, 0, 100, 20, 87, 0)
    paste_crop(img, pledit, 153, 0, 25, 20, 250, 0)

    for y in range(20, 78, 29):
        sh = min(29, 78 - y)
        paste_crop(img, pledit, 0, 42, 12, sh, 0, y)
        paste_crop(img, pledit, 31, 42, 20, sh, 255, y)

    paste_crop(img, pledit, 0, 72, 125, 38, 0, 78)
    paste_crop(img, pledit, 126, 72, 150, 38, 125, 78)
    return img


def main():
    wsz_paths = sys.argv[1:]
    if not wsz_paths:
        print("Usage: wsz_to_gsp.py <skin1.wsz> [skin2.wsz ...]")
        sys.exit(1)

    out_root = Path("gsp_skins")
    out_root.mkdir(exist_ok=True)
    ph_dir = Path("scenes/assets")
    ph_dir.mkdir(parents=True, exist_ok=True)

    # Create opaque 275x116 placeholder PNGs for ESP-GSP compile-time pixel format lock
    Image.new("RGB", (W, H), (24, 28, 36)).save(ph_dir / "player_ph.png")
    Image.new("RGB", (W, H), (16, 20, 28)).save(ph_dir / "pl_ph.png")

    for p_str in wsz_paths:
        p = Path(p_str)
        skin_dir = out_root / p.stem
        skin_dir.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(p, "r") as zf:
            pl_colors = parse_pledit_txt(load_text(zf, "pledit.txt"))
            spec_color = parse_viscolor_txt(load_text(zf, "viscolor.txt"))
            player_qoi = encode_qoi_rgb(build_player_image(zf))
            pl_qoi = encode_qoi_rgb(build_pl_image(zf, pl_colors["normalbg"]))

        (skin_dir / "player.qoi").write_bytes(player_qoi)
        (skin_dir / "pl.qoi").write_bytes(pl_qoi)
        (skin_dir / "skin.txt").write_text(
            f"normal={pl_colors['normal']:06X}\n"
            f"current={pl_colors['current']:06X}\n"
            f"normalbg={pl_colors['normalbg']:06X}\n"
            f"selectedbg={pl_colors['selectedbg']:06X}\n"
            f"spec={spec_color:06X}\n",
            encoding="ascii",
        )
        print(f"Converted {p.stem}: player.qoi={len(player_qoi)} B, pl.qoi={len(pl_qoi)} B")


if __name__ == "__main__":
    main()
