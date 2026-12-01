#!/usr/bin/env python3
"""
Extract Logy's authentic battle voice clips (odd IDs 649..863 -> VoiceNo 15649..15863)
from Atelier Shallie DX (both English Voice_EN and Japanese Voice) and pack them into
compact Series15000.fp / Series15000.fpl archives for Atelier Sophie DX's VFS overlay.
"""
import os
import struct
from collections import Counter

SHALLIE_SOUND = "/home/justin/.local/share/Steam/steamapps/common/Atelier Shallie DX/Data/x64/Sound"
SOPHIE_SOUND = "/home/justin/.local/share/Steam/steamapps/common/Atelier Sophie DX/Data/Win32/Sound"
OUT_SOUND = "/home/justin/.local/share/Steam/steamapps/common/Atelier Sophie DX/Mods/PlayableLogy/VFS/Sound"


def build_logy_series15000(sh_sub: str, so_sub: str):
    sh_fpl_path = os.path.join(SHALLIE_SOUND, sh_sub, "Series15000.fpl")
    sh_fp_path = os.path.join(SHALLIE_SOUND, sh_sub, "Series15000.fp")
    so_fpl_path = os.path.join(SOPHIE_SOUND, so_sub, "Series15000.fpl")
    so_fp_path = os.path.join(SOPHIE_SOUND, so_sub, "Series15000.fp")

    # Read a single silent dummy KOVS from Sophie's empty Series15000.fp[0]
    so_fpl = open(so_fpl_path, "rb").read()
    dummy_sz, dummy_off = struct.unpack_from("<II", so_fpl, 4)
    with open(so_fp_path, "rb") as f:
        f.seek(dummy_off)
        dummy_blob = f.read(dummy_sz)

    # Read Shallie Series15000.fpl
    sh_fpl = open(sh_fpl_path, "rb").read()
    cnt = struct.unpack_from("<I", sh_fpl, 0)[0]
    assert cnt == 1000
    entries = [struct.unpack_from("<II", sh_fpl, 4 + i * 8) for i in range(cnt)]
    sh_dummy_sz = Counter(sz for sz, _ in entries).most_common(1)[0][0]

    # Build compact .fp: offset 0 = silent dummy KOVS, followed by all real clips in 648..999
    # (Logy uses odd IDs in 15649..15687 AND consecutive even+odd triplets in 15691..15771!)
    fp_out = bytearray(dummy_blob)
    fpl_entries = [(len(dummy_blob), 0)] * cnt
    copied = 0
    with open(sh_fp_path, "rb") as sh_fp:
        for idx in range(648, cnt):
            sz, off = entries[idx]
            if sz != sh_dummy_sz and sz > 0:
                sh_fp.seek(off)
                clip = sh_fp.read(sz)
                new_off = len(fp_out)
                fp_out += clip
                fpl_entries[idx] = (len(clip), new_off)
                copied += 1

    out_dir = os.path.join(OUT_SOUND, so_sub)
    os.makedirs(out_dir, exist_ok=True)
    out_fp = os.path.join(out_dir, "Series15000.fp")
    out_fpl = os.path.join(out_dir, "Series15000.fpl")

    with open(out_fp, "wb") as f:
        f.write(fp_out)
    with open(out_fpl, "wb") as f:
        f.write(struct.pack("<I", cnt))
        for sz, off in fpl_entries:
            f.write(struct.pack("<II", sz, off))

    print(f"  [{so_sub:12s}] Packed {copied} Logy battle voice clips -> {out_fp} ({len(fp_out)/1024:.1f} KB)")


def main():
    print("=== Building Logy Battle Voice Banks (Series15000.fp / .fpl) ===")
    build_logy_series15000("Voice_EN", "EnglishVoice")
    build_logy_series15000("Voice", "Voice")
    print("Done!")


if __name__ == "__main__":
    main()
