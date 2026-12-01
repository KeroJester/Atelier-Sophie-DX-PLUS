#!/usr/bin/env python3
"""
Port Logy's authentic Alchemic Sword artwork from Atelier Shallie DX
(a16_item_414..417.g1t) into Atelier Sophie DX's reserved PC09 slots (ImageNo 271..275):
  - Large 512x512 DXT5 item art:  Mods/PlayableLogy/VFS/PACK00_02/Data/Win32/ui_JP/a17_item_l_271..275.g1t
  - Small 96x96 tiles in sheet 5: Mods/PlayableLogy/VFS/PACK00_02/Data/Win32/ui_JP/a17_item_s_05.g1t
    (replaces ONLY tiles 15..19 [ImageNo 271..275] at 4x4-aligned block boundaries,
     leaving all other 59 icons in a17_item_s_05.g1t 100% bit-for-bit untouched!)
"""
import os
import struct
from PIL import Image, ImageEnhance

from build_logy_swords import extract_from_pak

SOPHIE_PAK00_02 = "/home/justin/.local/share/Steam/steamapps/common/Atelier Sophie DX/PACK00_02.PAK"
SHALLIE_UI_DIR  = "/home/justin/.local/share/Steam/steamapps/common/Atelier Shallie DX/Data/x64/ui"
OUT_UI_DIR      = "/home/justin/.local/share/Steam/steamapps/common/Atelier Sophie DX/Mods/PlayableLogy/VFS/PACK00_02/Data/Win32/ui_JP"


def decode_dxt5(data: bytes, w: int, h: int) -> Image.Image:
    out = bytearray(w * h * 4)
    pos = 0
    for by in range(0, h, 4):
        for bx in range(0, w, 4):
            a0, a1 = data[pos], data[pos + 1]
            abits = int.from_bytes(data[pos + 2:pos + 8], "little")
            alphas = [a0, a1]
            if a0 > a1:
                for k in range(1, 7):
                    alphas.append(((7 - k) * a0 + k * a1) // 7)
            else:
                for k in range(1, 5):
                    alphas.append(((5 - k) * a0 + k * a1) // 5)
                alphas.extend([0, 255])
            c0, c1, cbits = struct.unpack_from("<HHI", data, pos + 8)
            pos += 16
            r0, g0, b0 = ((c0 >> 11) & 31) * 255 // 31, ((c0 >> 5) & 63) * 255 // 63, (c0 & 31) * 255 // 31
            r1, g1, b1 = ((c1 >> 11) & 31) * 255 // 31, ((c1 >> 5) & 63) * 255 // 63, (c1 & 31) * 255 // 31
            cols = [
                (r0, g0, b0),
                (r1, g1, b1),
                ((2 * r0 + r1) // 3, (2 * g0 + g1) // 3, (2 * b0 + b1) // 3),
                ((r0 + 2 * r1) // 3, (g0 + 2 * g1) // 3, (b0 + 2 * b1) // 3),
            ]
            for py in range(4):
                for px in range(4):
                    idx = py * 4 + px
                    a = alphas[(abits >> (3 * idx)) & 7]
                    r, g, b = cols[(cbits >> (2 * idx)) & 3]
                    o = ((by + py) * w + (bx + px)) * 4
                    out[o:o + 4] = bytes((r, g, b, a))
    return Image.frombytes("RGBA", (w, h), bytes(out))


def rgb_to_565(r: int, g: int, b: int) -> int:
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def encode_dxt5_block(pixels: list[tuple[int, int, int, int]]) -> bytes:
    # Alpha channel (DXT5 8-byte interpolated alpha)
    alphas = [p[3] for p in pixels]
    a_min, a_max = min(alphas), max(alphas)
    if a_max == a_min:
        a0, a1 = a_max, a_min
        abits = 0
    else:
        a0, a1 = a_max, a_min  # 8-level interpolation (a0 > a1)
        lut = [a0, a1] + [((7 - k) * a0 + k * a1) // 7 for k in range(1, 7)]
        abits = 0
        for i, a in enumerate(alphas):
            best_j = min(range(8), key=lambda j: abs(a - lut[j]))
            abits |= (best_j << (3 * i))

    # Color channel (DXT1 8-byte endpoint interpolation using min/max luminance of visible pixels)
    vis = [p for p in pixels if p[3] > 0]
    if not vis:
        return struct.pack("<BB", a0, a1) + abits.to_bytes(6, "little") + b"\x00" * 8

    # Pick endpoints by bounding box in RGB (inset slightly for cleaner gradients)
    rmin = min(p[0] for p in vis); rmax = max(p[0] for p in vis)
    gmin = min(p[1] for p in vis); gmax = max(p[1] for p in vis)
    bmin = min(p[2] for p in vis); bmax = max(p[2] for p in vis)
    c0 = rgb_to_565(rmax, gmax, bmax)
    c1 = rgb_to_565(rmin, gmin, bmin)
    if c0 < c1:
        c0, c1 = c1, c0
    if c0 == c1:
        cbits = 0
    else:
        r0, g0, b0 = ((c0 >> 11) & 31) * 255 // 31, ((c0 >> 5) & 63) * 255 // 63, (c0 & 31) * 255 // 31
        r1, g1, b1 = ((c1 >> 11) & 31) * 255 // 31, ((c1 >> 5) & 63) * 255 // 63, (c1 & 31) * 255 // 31
        cols = [
            (r0, g0, b0),
            (r1, g1, b1),
            ((2 * r0 + r1) // 3, (2 * g0 + g1) // 3, (2 * b0 + b1) // 3),
            ((r0 + 2 * r1) // 3, (g0 + 2 * g1) // 3, (b0 + 2 * b1) // 3),
        ]
        cbits = 0
        for i, (r, g, b, _) in enumerate(pixels):
            best_j = min(range(4), key=lambda j: (r - cols[j][0]) ** 2 + (g - cols[j][1]) ** 2 + (b - cols[j][2]) ** 2)
            cbits |= (best_j << (2 * i))

    return struct.pack("<BB", a0, a1) + abits.to_bytes(6, "little") + struct.pack("<HHI", c0, c1, cbits)


def encode_dxt5(img: Image.Image) -> bytes:
    w, h = img.size
    px = img.load()
    out = bytearray((w // 4) * (h // 4) * 16)
    pos = 0
    for by in range(0, h, 4):
        for bx in range(0, w, 4):
            blk = [px[bx + x, by + y] for y in range(4) for x in range(4)]
            out[pos:pos + 16] = encode_dxt5_block(blk)
            pos += 16
    return bytes(out)


def load_shallie_icon(num: int) -> Image.Image:
    d = open(os.path.join(SHALLIE_UI_DIR, f"a16_item_{num}.g1t"), "rb").read()
    _, _, _, toff, _ = struct.unpack_from("<4s4sIII", d, 0)
    to = toff + struct.unpack_from("<I", d, toff)[0]
    hs = 8 + (struct.unpack_from("<I", d, to + 8)[0] if d[to + 7] & 0x10 else 0)
    return decode_dxt5(d[to + hs:], 256, 256)


def make_steel_variant(img: Image.Image) -> Image.Image:
    # Subtle bright steel-silver tint for Metal Sword (272) so all 5 icons are visually distinct
    r, g, b, a = img.split()
    rgb = Image.merge("RGB", (r, g, b))
    rgb = ImageEnhance.Color(rgb).enhance(0.35)
    rgb = ImageEnhance.Brightness(rgb).enhance(1.22)
    r2, g2, b2 = rgb.split()
    return Image.merge("RGBA", (r2, g2, b2, a))


def fit_icon_centered(src: Image.Image, target_size: int, pad: int) -> Image.Image:
    bbox = src.getbbox()
    cropped = src.crop(bbox) if bbox else src
    cw, ch = cropped.size
    avail = target_size - 2 * pad
    scale = min(avail / cw, avail / ch)
    nw, nh = max(1, int(round(cw * scale))), max(1, int(round(ch * scale)))
    resized = cropped.resize((nw, nh), Image.LANCZOS)
    canvas = Image.new("RGBA", (target_size, target_size), (0, 0, 0, 0))
    ox = (target_size - nw) // 2
    oy = (target_size - nh) // 2
    canvas.paste(resized, (ox, oy), resized)
    return canvas


def main():
    os.makedirs(OUT_UI_DIR, exist_ok=True)
    print("=== Porting Logy's 5 Authentic Shallie Alchemic Sword Icons (ImageNo 271..275) ===")

    im_445 = load_shallie_icon(445)  # Alchemic Sword (silver/gold gear hilt)
    im_446 = load_shallie_icon(446)  # Astral Blade (dark winged hilt)
    im_447 = load_shallie_icon(447)  # Elemental Sword (crystal blue hilt)
    im_448 = load_shallie_icon(448)  # Tauzent Blitz (golden blade)

    sword_arts = {
        271: ("Alchemic Sword",  im_445),
        272: ("Metal Sword",     make_steel_variant(im_446)),
        273: ("Elemental Sword", im_447),
        274: ("Astral Blade",    im_446),
        275: ("Tauzent Blitz",   im_448),
    }

    # 1. Build 5 large 512x512 DXT5 G1Ts (a17_item_l_271..275.g1t) using a17_item_l_246.g1t PC header (plat=0x0a, fmt=0x5b!)
    tmpl_l = extract_from_pak(SOPHIE_PAK00_02, "a17_item_l_246.g1t")
    _, _, _, toff_l, _ = struct.unpack_from("<4s4sIII", tmpl_l, 0)
    to_l = toff_l + struct.unpack_from("<I", tmpl_l, toff_l)[0]
    hs_l = 8 + (struct.unpack_from("<I", tmpl_l, to_l + 8)[0] if tmpl_l[to_l + 7] & 0x10 else 0)
    hdr_l = tmpl_l[:to_l + hs_l]
    assert len(hdr_l) + 262144 == len(tmpl_l)

    for img_no, (name, src_im) in sword_arts.items():
        # Match Sophie's large item bbox (7..280 inside top-left 288x288 of 512x512!)
        canvas = Image.new("RGBA", (512, 512), (0, 0, 0, 0))
        fitted = fit_icon_centered(src_im, 288, pad=10)
        canvas.paste(fitted, (0, 0), fitted)
        dxt = encode_dxt5(canvas)
        out_path = os.path.join(OUT_UI_DIR, f"a17_item_l_{img_no}.g1t")
        with open(out_path, "wb") as f:
            f.write(hdr_l + dxt)
        print(f"  Wrote a17_item_l_{img_no}.g1t ({name}, {len(hdr_l) + len(dxt)} bytes)")

    # 2. Patch ONLY tiles 15..19 (ImageNo 271..275) inside Sophie's a17_item_s_05.g1t (1024x1024 DXT5)
    #    Sheet 5 = 8x8 grid of 96x96 icons (24x24 DXT5 blocks each!) in top-left 768x768.
    s05 = bytearray(extract_from_pak(SOPHIE_PAK00_02, "a17_item_s_05.g1t"))
    _, _, _, toff_s, _ = struct.unpack_from("<4s4sIII", s05, 0)
    to_s = toff_s + struct.unpack_from("<I", s05, toff_s)[0]
    hs_s = 8 + (struct.unpack_from("<I", s05, to_s + 8)[0] if s05[to_s + 7] & 0x10 else 0)
    pix_base = to_s + hs_s
    blocks_per_row = 1024 // 4  # 256 blocks

    for img_no, (name, src_im) in sword_arts.items():
        tile_idx = img_no - 256  # 15..19
        row, col = divmod(tile_idx, 8)
        tile_im = fit_icon_centered(src_im, 96, pad=4)
        tile_dxt = encode_dxt5(tile_im)  # 24 * 24 * 16 = 9216 bytes
        bx0 = col * 24
        by0 = row * 24
        for ty in range(24):
            src_off = ty * 24 * 16
            dst_off = pix_base + ((by0 + ty) * blocks_per_row + bx0) * 16
            s05[dst_off:dst_off + 24 * 16] = tile_dxt[src_off:src_off + 24 * 16]
        print(f"  Patched a17_item_s_05.g1t tile ({row},{col}) = ImageNo {img_no} ({name})")

    out_s05 = os.path.join(OUT_UI_DIR, "a17_item_s_05.g1t")
    with open(out_s05, "wb") as f:
        f.write(s05)
    print(f"Wrote {out_s05} ({len(s05)} bytes)")


if __name__ == "__main__":
    main()
