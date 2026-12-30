#!/usr/bin/env python3
"""Convert Winamp .wsz skins into LVGL 9.x Player (275x116) + PL (275x116) assets.

Generates:
  1. Standalone .lvskin files in lvgl_skins/ (RGB565)
  2. RLE-compressed embedded C tables in main/lvgl_skins_data.{h,c}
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
    data = zf.read(info)
    try:
        return Image.open(io.BytesIO(data)).convert("RGB")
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
    # Row 10-15 is typically mid-bar spectrum color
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

    # Top bar (20px)
    paste_crop(img, pledit, 0, 0, 25, 20, 0, 0)
    for x in range(25, 250, 25):
        paste_crop(img, pledit, 127, 0, min(25, 250 - x), 20, x, 0)
    paste_crop(img, pledit, 26, 0, 100, 20, 87, 0)
    paste_crop(img, pledit, 153, 0, 25, 20, 250, 0)

    # Left & Right borders (y = 20..78)
    for y in range(20, 78, 29):
        sh = min(29, 78 - y)
        paste_crop(img, pledit, 0, 42, 12, sh, 0, y)
        paste_crop(img, pledit, 31, 42, 20, sh, 255, y)

    # Bottom bar (38px, y = 78..116)
    paste_crop(img, pledit, 0, 72, 125, 38, 0, 78)
    paste_crop(img, pledit, 126, 72, 150, 38, 125, 78)
    return img


def image_to_rgb565_u16(img: Image.Image):
    pixels = []
    for r, g, b in img.getdata():
        c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
        pixels.append(c)
    return pixels


def rle_encode_u16(pixels):
    """Simple 16-bit RLE:
    - Repeat run (len >= 3): [0x8000 | count (3..32767), value]
    - Literal run: [count (1..32767), v0, v1, ...]
    """
    out = bytearray()
    n = len(pixels)
    i = 0
    while i < n:
        # Check repeat run
        run = 1
        while i + run < n and pixels[i + run] == pixels[i] and run < 32767:
            run += 1
        if run >= 3:
            out += struct.pack("<HH", 0x8000 | run, pixels[i])
            i += run
        else:
            lit_start = i
            lit_len = 0
            while i < n and lit_len < 32767:
                # Stop literal if a repeat run of >=3 starts here
                if i + 2 < n and pixels[i] == pixels[i + 1] == pixels[i + 2]:
                    break
                i += 1
                lit_len += 1
            out += struct.pack("<H", lit_len)
            for v in pixels[lit_start : lit_start + lit_len]:
                out += struct.pack("<H", v)
    return bytes(out)


def sanitize_ident(name: str) -> str:
    return re.sub(r"[^a-zA-Z0-9_]", "_", name)


def main():
    wsz_paths = sys.argv[1:]
    if not wsz_paths:
        print("Usage: wsz_to_lvgl.py <skin1.wsz> [skin2.wsz ...]")
        sys.exit(1)

    out_dir = Path("lvgl_skins")
    out_dir.mkdir(exist_ok=True)

    skins = []
    total_rle = 0
    for p_str in wsz_paths:
        p = Path(p_str)
        name = p.stem
        with zipfile.ZipFile(p, "r") as zf:
            pl_colors = parse_pledit_txt(load_text(zf, "pledit.txt"))
            spec_color = parse_viscolor_txt(load_text(zf, "viscolor.txt"))
            player_img = build_player_image(zf)
            pl_img = build_pl_image(zf, pl_colors["normalbg"])

        player_u16 = image_to_rgb565_u16(player_img)
        pl_u16 = image_to_rgb565_u16(pl_img)
        player_rle = rle_encode_u16(player_u16)
        pl_rle = rle_encode_u16(pl_u16)
        total_rle += len(player_rle) + len(pl_rle)

        # Save standalone .lvskin (magic + colors + raw RGB565 player + raw RGB565 pl)
        lvskin_path = out_dir / f"{name}.lvskin"
        with lvskin_path.open("wb") as f:
            f.write(b"LVSK")
            f.write(struct.pack("<HHIIIII", W, H,
                                pl_colors["normal"], pl_colors["current"],
                                pl_colors["normalbg"], pl_colors["selectedbg"],
                                spec_color))
            for v in player_u16:
                f.write(struct.pack("<H", v))
            for v in pl_u16:
                f.write(struct.pack("<H", v))

        skins.append({
            "name": name,
            "ident": sanitize_ident(name),
            "colors": pl_colors,
            "spec_color": spec_color,
            "player_rle": player_rle,
            "pl_rle": pl_rle,
        })
        print(f"Converted {name}: player_rle={len(player_rle)} B, pl_rle={len(pl_rle)} B, lvskin={lvskin_path}")

    print(f"Total RLE size for {len(skins)} skins: {total_rle} bytes ({total_rle/1024:.1f} KB)")

    # Write main/lvgl_skins_data.h
    h_path = Path("main/lvgl_skins_data.h")
    with h_path.open("w", encoding="utf-8") as f:
        f.write("#pragma once\n#include <stddef.h>\n#include <stdint.h>\n\n")
        f.write(f"#define LVGL_SKIN_WIDTH  {W}U\n")
        f.write(f"#define LVGL_SKIN_HEIGHT {H}U\n")
        f.write(f"#define LVGL_SKIN_COUNT  {len(skins)}U\n\n")
        f.write("typedef struct {\n")
        f.write("    const char *name;\n")
        f.write("    uint32_t pl_normal;\n")
        f.write("    uint32_t pl_current;\n")
        f.write("    uint32_t pl_normal_bg;\n")
        f.write("    uint32_t pl_selected_bg;\n")
        f.write("    uint32_t spec_color;\n")
        f.write("    const uint8_t *player_rle;\n")
        f.write("    size_t player_rle_size;\n")
        f.write("    const uint8_t *pl_rle;\n")
        f.write("    size_t pl_rle_size;\n")
        f.write("} lvgl_embedded_skin_t;\n\n")
        f.write("extern const lvgl_embedded_skin_t LVGL_EMBEDDED_SKINS[LVGL_SKIN_COUNT];\n")
        f.write("void lvgl_skin_rle_decode(const uint8_t *src, size_t src_len, uint16_t *dst, size_t max_pixels);\n")

    # Write main/lvgl_skins_data.c
    c_path = Path("main/lvgl_skins_data.c")
    with c_path.open("w", encoding="utf-8") as f:
        f.write('#include "lvgl_skins_data.h"\n\n')
        for s in skins:
            for kind, data in [("player", s["player_rle"]), ("pl", s["pl_rle"])]:
                f.write(f"static const uint8_t SKIN_{s['ident']}_{kind}[] = {{\n")
                for i in range(0, len(data), 16):
                    chunk = ", ".join(f"0x{b:02x}" for b in data[i : i + 16])
                    f.write(f"    {chunk},\n")
                f.write("};\n\n")
        f.write("const lvgl_embedded_skin_t LVGL_EMBEDDED_SKINS[LVGL_SKIN_COUNT] = {\n")
        for s in skins:
            c = s["colors"]
            f.write("    {\n")
            f.write(f'        .name = "{s["name"]}",\n')
            f.write(f'        .pl_normal = 0x{c["normal"]:06X}U,\n')
            f.write(f'        .pl_current = 0x{c["current"]:06X}U,\n')
            f.write(f'        .pl_normal_bg = 0x{c["normalbg"]:06X}U,\n')
            f.write(f'        .pl_selected_bg = 0x{c["selectedbg"]:06X}U,\n')
            f.write(f'        .spec_color = 0x{s["spec_color"]:06X}U,\n')
            f.write(f'        .player_rle = SKIN_{s["ident"]}_player,\n')
            f.write(f'        .player_rle_size = sizeof(SKIN_{s["ident"]}_player),\n')
            f.write(f'        .pl_rle = SKIN_{s["ident"]}_pl,\n')
            f.write(f'        .pl_rle_size = sizeof(SKIN_{s["ident"]}_pl),\n')
            f.write("    },\n")
        f.write("};\n\n")
        f.write("""void lvgl_skin_rle_decode(const uint8_t *src, size_t src_len, uint16_t *dst, size_t max_pixels)
{
    size_t pos = 0;
    size_t out = 0;
    while (pos + 2 <= src_len && out < max_pixels) {
        uint16_t hdr = (uint16_t)src[pos] | ((uint16_t)src[pos + 1] << 8);
        pos += 2;
        if (hdr & 0x8000U) {
            size_t cnt = hdr & 0x7FFFU;
            if (pos + 2 > src_len) break;
            uint16_t val = (uint16_t)src[pos] | ((uint16_t)src[pos + 1] << 8);
            pos += 2;
            while (cnt-- > 0 && out < max_pixels) {
                dst[out++] = val;
            }
        } else {
            size_t cnt = hdr;
            while (cnt-- > 0 && pos + 2 <= src_len && out < max_pixels) {
                dst[out++] = (uint16_t)src[pos] | ((uint16_t)src[pos + 1] << 8);
                pos += 2;
            }
        }
    }
}
""")


if __name__ == "__main__":
    main()
