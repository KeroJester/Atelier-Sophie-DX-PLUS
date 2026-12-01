#!/usr/bin/env python3
"""
Atelier Sophie DX - Playable Logy Animation & Asset Builder
Retargets Logy's battle animations from Atelier Shallie DX (PC61) onto
Atelier Sophie DX's Logy skeleton (PC09A) losslessly at the G1A_0042 spline level,
and packs them into Sophie DX's chunked-zlib CRAE (.elixir.gz) format.
"""

import math
import os
import struct
import sys
import zlib

SOPHIE_ROOT = "/home/justin/.local/share/Steam/steamapps/common/Atelier Sophie DX"
SHALLIE_PC61 = "/home/justin/.local/share/Steam/steamapps/common/Atelier Shallie DX/Data/x64/Character/PC61"
OUT_CHARA_DIR = os.path.join(SOPHIE_ROOT, "Mods", "PlayableLogy", "VFS", "PACK00_01", "Data", "Win32", "Character", "PC09A")


# ============================================================================
# PAK Reader (A17/Sophie DX)
# ============================================================================
def read_pak_files(pak_path, select):
    """Yield decoded names and contents for entries selected from one PAK index."""
    with open(pak_path, "rb") as stream:
        _, count, _, _ = struct.unpack("<IIII", stream.read(16))
        index = stream.read(count * 160)
        data_base = 16 + count * 160
        for offset in range(0, len(index), 160):
            entry = index[offset:offset + 160]
            key = entry[132:152]
            name = bytes(byte ^ key[i % 20] for i, byte in enumerate(entry[:128]))
            name = name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
            if not select(name):
                continue
            size, = struct.unpack_from("<I", entry, 128)
            relative, = struct.unpack_from("<I", entry, 152)
            stream.seek(data_base + relative)
            yield name, bytes(byte ^ key[i % 20] for i, byte in enumerate(stream.read(size)))


def read_pak_file(pak_path, target_path):
    target = target_path.casefold()
    with_pak = read_pak_files(pak_path, lambda name: name.casefold() == target)
    try:
        return next(with_pak)[1]
    except StopIteration:
        raise FileNotFoundError(f"{target_path} not found in {pak_path}") from None
    finally:
        with_pak.close()


# ============================================================================
# Sophie Chunked-Zlib <-> CRAE (.elixir.gz)
# ============================================================================
def decompress_gust_gz(data):
    out = bytearray()
    pos = 0
    while pos + 4 <= len(data):
        csz = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        if csz == 0 or pos + csz > len(data):
            break
        out.extend(zlib.decompress(data[pos : pos + csz]))
        pos += csz
    return bytes(out)


def compress_gust_gz(data, chunk_size=16384):
    out = bytearray()
    for pos in range(0, len(data), chunk_size):
        comp = zlib.compress(data[pos : pos + chunk_size], level=6)
        out += struct.pack("<I", len(comp))
        out += comp
    out += struct.pack("<I", 0)
    return bytes(out)


def read_crae(data):
    magic, ver, data_sz, hdr_sz, tbl_sz, count, unk = struct.unpack_from("<4s6I", data, 0)
    assert magic == b"CRAE", f"Bad CRAE magic: {magic!r}"
    entries = []
    for i in range(count):
        off = hdr_sz + i * 56
        e_off, e_sz = struct.unpack_from("<II", data, off)
        name = data[off + 8 : off + 56].split(b"\x00", 1)[0].decode("ascii", errors="replace")
        entries.append((name, data[e_off : e_off + e_sz]))
    return entries


def pack_crae(entries):
    hdr_sz = 0x1C
    count = len(entries)
    tbl_sz = count * 56
    cur_off = hdr_sz + tbl_sz
    table = bytearray()
    blobs = bytearray()
    for name, blob in entries:
        nb = name.encode("ascii")[:47]
        nb = nb + b"\x00" * (48 - len(nb))
        table += struct.pack("<II", cur_off, len(blob)) + nb
        blobs += blob
        cur_off += len(blob)
    header = struct.pack("<4s6I", b"CRAE", 1, len(blobs), hdr_sz, tbl_sz, count, 10)
    return bytes(header) + bytes(table) + bytes(blobs)


def read_oid(oid_bytes):
    pos = 0
    names = []
    while pos < len(oid_bytes):
        ln = oid_bytes[pos]
        pos += 1
        if ln == 0:
            break
        names.append(oid_bytes[pos : pos + ln].decode("ascii", errors="ignore"))
        pos += ln
    return names


# ============================================================================
# Lossless G1A_0042 Skeletal Bone-ID Retargeter
# ============================================================================
def parse_g1a_bones(g1a):
    """Parse a skeletal G1A_0042 into (header_0x30, duration, bone_dict[bid] = (flags, [(kc, raw_coeff_bytes, times_tuple), ...]))."""
    assert g1a[:8] == b"_A1G2400", f"Unexpected G1A magic: {g1a[:8]!r}"
    dur = struct.unpack_from("<f", g1a, 0x10)[0]
    bc, maxid = struct.unpack_from("<HH", g1a, 0x30)
    bones = {}
    for bi in range(bc):
        bid, off16 = struct.unpack_from("<II", g1a, 0x34 + bi * 8)
        bbase = 0x30 + off16 * 16
        bflags = struct.unpack_from("<I", g1a, bbase)[0]
        tracks = []
        for tr in range(10):
            kc, blk = struct.unpack_from("<II", g1a, bbase + 4 + tr * 8)
            toff = bbase + blk * 16
            coeff_bytes = g1a[toff : toff + kc * 16]
            times = struct.unpack_from(f"<{kc}f", g1a, toff + kc * 16)
            tracks.append((kc, coeff_bytes, times))
        bones[bid] = (bflags, tracks)
    return bytearray(g1a[:0x30]), dur, bones


def make_static_bone_from_rest(rest_bone, dur):
    """Create a 1-keyframe constant track from a rest-pose bone's t=0 values."""
    bflags, tracks = rest_bone
    out_tracks = []
    for kc, coeff_bytes, times in tracks:
        a, b, c, d_ = struct.unpack_from("<4f", coeff_bytes, 0)
        # Constant cubic spline: 0*u^3 + 0*u^2 + 0*u + d_
        c1 = struct.pack("<4f", 0.0, 0.0, 0.0, d_)
        out_tracks.append((1, c1, (0.0,)))
    return (bflags, out_tracks)


def serialize_g1a_bones(hdr, target_bc, bones_by_bid):
    """Serialize remapped bone tracks into a valid 16-byte-aligned G1A_0042."""
    bids = sorted(bones_by_bid.keys())
    assert len(bids) == target_bc
    maxid = bids[-1]

    # Layout:
    #   [0x00 .. 0x30)            48-byte header
    #   [0x30 .. 0x34)            bc (u16), maxid (u16)
    #   [0x34 .. 0x34 + bc*8)     bone table (bid, off16)
    #   aligned to 16 bytes -> bone_hdr_base
    #   [bone_hdr_base .. data_start)  bc * 96 bytes (6 * 16 per bone)
    #   [data_start .. EOF)       16-byte aligned track spline+time blocks
    table_end = 0x34 + target_bc * 8
    bone_hdr_base = ((table_end + 15) // 16) * 16
    data_start = bone_hdr_base + target_bc * 96

    bone_table = bytearray()
    bone_hdrs = bytearray()
    data_blobs = bytearray()

    for i, bid in enumerate(bids):
        bbase = bone_hdr_base + i * 96
        off16 = (bbase - 0x30) // 16
        bone_table += struct.pack("<II", bid, off16)

        bflags, tracks = bones_by_bid[bid]
        bh = bytearray(96)
        struct.pack_into("<I", bh, 0, bflags)
        for tr in range(10):
            kc, coeff_bytes, times = tracks[tr]
            toff = data_start + len(data_blobs)
            assert (toff - bbase) % 16 == 0
            blk = (toff - bbase) // 16
            struct.pack_into("<II", bh, 4 + tr * 8, kc, blk)
            tbytes = struct.pack(f"<{kc}f", *times)
            block = coeff_bytes + tbytes
            pad = (16 - (len(block) % 16)) % 16
            data_blobs += block + b"\x00" * pad
        bone_hdrs += bh

    total_len = data_start + len(data_blobs)
    assert total_len % 16 == 0
    struct.pack_into("<I", hdr, 0x08, total_len // 16)
    struct.pack_into("<I", hdr, 0x14, data_start // 16)

    out = bytearray()
    out += hdr
    out += struct.pack("<HH", target_bc, maxid)
    out += bone_table
    out += b"\x00" * (bone_hdr_base - len(out))
    out += bone_hdrs
    out += data_blobs
    assert len(out) == total_len
    return bytes(out)


def retarget_g1a(shallie_g1a, sh_name_to_id, sophie_oid, sophie_rest_bones):
    hdr, dur, sh_bones = parse_g1a_bones(shallie_g1a)
    target_bc = len(sophie_rest_bones)  # 223 (bids 0..222)
    out_bones = {}
    matched = 0
    for s_bid in range(target_bc):
        bname = sophie_oid[s_bid]
        sh_bid = sh_name_to_id.get(bname)
        if sh_bid is not None and sh_bid in sh_bones:
            out_bones[s_bid] = sh_bones[sh_bid]
            matched += 1
        else:
            out_bones[s_bid] = make_static_bone_from_rest(sophie_rest_bones[s_bid], dur)
    return serialize_g1a_bones(hdr, target_bc, out_bones), matched


def is_facial_g1a(name):
    return "_M_Brw_" in name or "_M_Eye_" in name or "_M_Mth_" in name


def verify_g1a(g1a, expected_bc):
    assert g1a[:8] == b"_A1G2400"
    fsz = struct.unpack_from("<I", g1a, 0x08)[0]
    assert fsz * 16 == len(g1a), f"fsz mismatch: {fsz*16} != {len(g1a)}"
    bc, maxid = struct.unpack_from("<HH", g1a, 0x30)
    assert bc == expected_bc and maxid == expected_bc - 1
    for bi in range(bc):
        bid, off16 = struct.unpack_from("<II", g1a, 0x34 + bi * 8)
        bbase = 0x30 + off16 * 16
        assert bbase + 96 <= len(g1a)
        for tr in range(10):
            kc, blk = struct.unpack_from("<II", g1a, bbase + 4 + tr * 8)
            toff = bbase + blk * 16
            assert toff + kc * 20 <= len(g1a)
            a, b, c, d_ = struct.unpack_from("<4f", g1a, toff)
            assert all(math.isfinite(v) for v in (a, b, c, d_))


def main():
    os.makedirs(OUT_CHARA_DIR, exist_ok=True)
    pak01 = os.path.join(SOPHIE_ROOT, "PACK00_01.PAK")

    # 1. Load Sophie PC09A Oid + Rest Pose + Original BASE_MOTION1
    # Prefer our sword-enhanced VFS PC09A_MODEL.elixir.gz if it exists so sword bones are animated too!
    vfs_model = os.path.join(OUT_CHARA_DIR, "PC09A_MODEL.elixir.gz")
    if os.path.exists(vfs_model):
        with open(vfs_model, "rb") as f:
            s_mod = dict(read_crae(decompress_gust_gz(f.read())))
        print(f"[INFO] Using sword-enhanced PC09A_MODEL from {vfs_model}")
    else:
        s_mod = dict(read_crae(decompress_gust_gz(read_pak_file(pak01, "\\Data\\Win32\\Character\\PC09A\\PC09A_MODEL.elixir.gz"))))
    sophie_oid = read_oid(s_mod["PC09A_MODELOid.bin"])
    s_base_entries = read_crae(decompress_gust_gz(read_pak_file(pak01, "\\Data\\Win32\\Character\\PC09A\\PC09A_BASE_MOTION1.elixir.gz")))
    s_base_dict = dict(s_base_entries)
    _, _, sophie_rest_bones = parse_g1a_bones(s_base_dict["PC09A_F_DEF.g1a"])
    print(f"[INFO] Sophie PC09A: {len(sophie_oid)} Oid names, {len(sophie_rest_bones)} skeleton bones")

    # 2. Load Shallie PC61 Oid + BASE_MOTION1
    with open(os.path.join(SHALLIE_PC61, "PC61_MODEL.elixir.gz"), "rb") as f:
        sh_mod = dict(read_crae(f.read()))
    sh_oid = read_oid(sh_mod["PC61_MODELOid.bin"])
    sh_name_to_id = {n: i for i, n in enumerate(sh_oid)}
    # Alias PC09A's H_4_HammerRoot to Shallie's animated world-space weapon root H_4_WepRoot!
    if "H_4_WepRoot" in sh_name_to_id:
        sh_name_to_id["H_4_HammerRoot"] = sh_name_to_id["H_4_WepRoot"]
    # Alias PC09A's weapon visibility/RFN bone (0xc1) to Shallie's H_4_RFN_M_Wep_A_Sword1 (scale=1.0 vs F_DEF's 0.0)!
    if "H_4_RFN_M_Wep_A_Sword1" in sh_name_to_id:
        sh_name_to_id["H_4_RFN_M_Opt_A_Hammer"] = sh_name_to_id["H_4_RFN_M_Wep_A_Sword1"]
    print(f"[INFO] Shallie PC61: {len(sh_oid)} Oid names")

    with open(os.path.join(SHALLIE_PC61, "PC61_BASE_MOTION1.elixir.gz"), "rb") as f:
        sh_base_entries = read_crae(f.read())

    # 3. Build merged PC09A_BASE_MOTION1.elixir.gz
    # Keep ALL original Sophie PC09A field/town motions + add retargeted Shallie battle base motions & F_RUN!
    merged_base = list(s_base_entries)
    existing_names = {n for n, _ in merged_base}

    base_map = [
        ("PC61_B_WAIT",     "PC09A_B_WAIT"),
        ("PC61_B_PINCH",    "PC09A_B_PINCH"),
        ("PC61_B_BREAK",    "PC09A_B_BREAK"),
        ("PC61_B_DAMAGE_S", "PC09A_B_DAMAGE"),
        ("PC61_B_DAMAGE_S", "PC09A_B_DAMAGE_S"),
        ("PC61_B_DAMAGE_L", "PC09A_B_DAMAGE_L"),
        ("PC61_F_RUN",      "PC09A_F_RUN"),
    ]
    sh_base_dict = dict(sh_base_entries)
    for src_prefix, dst_prefix in base_map:
        for suffix in ["", "_M_Brw_B_Def", "_M_Eye_B_Def", "_M_Mth_B_Def"]:
            src_name = f"{src_prefix}{suffix}.g1a"
            dst_name = f"{dst_prefix}{suffix}.g1a"
            if src_name not in sh_base_dict or dst_name in existing_names:
                continue
            blob = sh_base_dict[src_name]
            if not is_facial_g1a(src_name):
                blob, matched = retarget_g1a(blob, sh_name_to_id, sophie_oid, sophie_rest_bones)
                verify_g1a(blob, len(sophie_rest_bones))
                print(f"  [BASE] {src_name} -> {dst_name} ({matched}/{len(sophie_rest_bones)} bones matched)")
            merged_base.append((dst_name, blob))
            existing_names.add(dst_name)

    base_out = os.path.join(OUT_CHARA_DIR, "PC09A_BASE_MOTION1.elixir.gz")
    with open(base_out, "wb") as f:
        f.write(compress_gust_gz(pack_crae(merged_base)))
    print(f"[OK] Wrote {base_out} ({len(merged_base)} entries)")

    # 4. Build standalone battle motion .elixir.gz files
    standalone_map = [
        ("PC61_B_ATTACK_01",  "PC09A_B_ATTACK_01"),
        ("PC61_B_ATTACK_02",  "PC09A_B_ATTACK_02"),
        ("PC61_B_ATTACK_03",  "PC09A_B_ATTACK_03"),
        ("PC61_B_ATTACK_04",  "PC09A_B_ATTACK_04"),
        ("PC61_B_S_COMBO",    "PC09A_B_ATTACK_05"),
        ("PC61_B_GUARD",      "PC09A_B_GUARD"),
        ("PC61_B_DOWNALL",    "PC09A_B_DOWNALL"),
        ("PC61_B_RUN",        "PC09A_B_RUN"),
        ("PC61_B_WINACT",     "PC09A_B_WINACT"),
        ("PC61_B_LVUP",       "PC09A_B_LVUP"),
        ("PC61_B_BURST",      "PC09A_B_BURST"),
        ("PC61_B_S_ATTACK",   "PC09A_B_S_ATTACK_1"),
        ("PC61_B_S_ATTACK",   "PC09A_B_S_ATTACK"),
        ("PC61_B_S_GUARD",    "PC09A_B_S_GUARD_1"),
        ("PC61_B_S_GUARD",    "PC09A_B_S_GUARD_2"),
        ("PC61_B_S_GUARD",    "PC09A_B_S_GUARD"),
        ("PC61_B_CHANGE_IN",  "PC09A_B_S_COMBO_IN"),
        ("PC61_B_S_COMBO",    "PC09A_B_S_COMBO_1"),
        ("PC61_B_ATTACK_02",  "PC09A_B_S_COMBO_2"),
        ("PC61_B_ATTACK_03",  "PC09A_B_S_COMBO_3"),
        ("PC61_B_S_SPECIAL",  "PC09A_B_S_SPECIAL"),
        ("PC61_B_ITEM_01",    "PC09A_B_ITEM_01"),
        ("PC61_B_ITEM_02",    "PC09A_B_ITEM_02"),
        ("PC61_B_ITEM_03",    "PC09A_B_ITEM_03"),
    ]

    for src_tag, dst_tag in standalone_map:
        src_path = os.path.join(SHALLIE_PC61, f"{src_tag}.elixir.gz")
        with open(src_path, "rb") as f:
            src_entries = read_crae(f.read())
        out_entries = []
        for ename, eblob in src_entries:
            new_name = ename.replace(src_tag, dst_tag, 1)
            if not is_facial_g1a(ename):
                eblob, matched = retarget_g1a(eblob, sh_name_to_id, sophie_oid, sophie_rest_bones)
                verify_g1a(eblob, len(sophie_rest_bones))
            out_entries.append((new_name, eblob))
        out_path = os.path.join(OUT_CHARA_DIR, f"{dst_tag}.elixir.gz")
        with open(out_path, "wb") as f:
            f.write(compress_gust_gz(pack_crae(out_entries)))
        print(f"  [OK] {src_tag} -> {dst_tag}.elixir.gz ({len(out_entries)} entries)")

    print("[DONE] All Logy battle animations built and verified!")


if __name__ == "__main__":
    main()
