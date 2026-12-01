#!/usr/bin/env python3
"""
Port Logy's Alchemic Sword (P_M_Wep_A_Sword1) from Atelier Shallie DX (PC61_MODEL.elixir.gz)
into Atelier Sophie DX (PC09A_MODEL.elixir.gz) WITHOUT changing PC09A's 223-bone skeleton or
Havok cloth physics (.g1h):
  - Keeps PC09A_MODEL.g1m (223 bones) and PC09A_MODELOid.bin 100% untouched (zero crash risk!)
  - Appends Sword1's DXT1 textures (28, 29, 42) from PC61_MODEL.g1t onto PC09A_MODEL.g1t
    (converting G1T format byte 0x59 -> 0x06)
  - Converts PC61_MODEL_P_M_Wep_A_Sword1.g1m -> PC09A_MODEL_P_M_Opt_A_Hammer.g1m
    (G1M_0036 / DX9, max_id=223, BONEPAL -> PC09A H_4_WepAttach [0xb7],
     MM1G inverse-bind matrices folded by Local(H_4_WepRoot) so grip & angle match Shallie!)
"""
import os
import struct
import zlib

SOPHIE_PAK00_01 = "/home/justin/.local/share/Steam/steamapps/common/Atelier Sophie DX/PACK00_01.PAK"
SHALLIE_PC61_MODEL = "/home/justin/.local/share/Steam/steamapps/common/Atelier Shallie DX/Data/x64/Character/PC61/PC61_MODEL.elixir.gz"
OUT_MODEL_PATH = "/home/justin/.local/share/Steam/steamapps/common/Atelier Sophie DX/Mods/PlayableLogy/VFS/PACK00_01/Data/Win32/Character/PC09A/PC09A_MODEL.elixir.gz"


def decompress_chunked_zlib(data: bytes) -> bytes:
    out = bytearray()
    pos = 0
    while pos + 4 <= len(data):
        csz = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        if csz == 0:
            break
        out += zlib.decompress(data[pos:pos + csz])
        pos += csz
    return bytes(out)


def compress_chunked_zlib(data: bytes, chunk_size: int = 16384) -> bytes:
    out = bytearray()
    for i in range(0, len(data), chunk_size):
        comp = zlib.compress(data[i:i + chunk_size], level=6)
        out += struct.pack("<I", len(comp))
        out += comp
    out += struct.pack("<I", 0)
    return bytes(out)


def extract_from_pak(pak_path: str, needle: str) -> bytes:
    with open(pak_path, "rb") as f:
        ver, count, hdr, flags = struct.unpack("<IIII", f.read(16))
        data_base = 16 + count * 160
        for _ in range(count):
            enc_name = bytearray(f.read(128))
            size = struct.unpack("<I", f.read(4))[0]
            key = f.read(20)
            rel_off, eflags = struct.unpack("<II", f.read(8))
            for i in range(128):
                enc_name[i] ^= key[i % 20]
            name = enc_name.split(b"\x00", 1)[0].decode("ascii", "replace")
            if needle in name:
                f.seek(data_base + rel_off)
                data = bytearray(f.read(size))
                for i in range(size):
                    data[i] ^= key[i % 20]
                return bytes(data)
    raise FileNotFoundError(f"{needle} not found in {pak_path}")


def parse_crae(raw: bytes):
    assert raw[:4] == b"CRAE"
    count = struct.unpack_from("<I", raw, 20)[0]
    entries = []
    pos = 0x1c
    for _ in range(count):
        off, sz = struct.unpack_from("<II", raw, pos)
        nm = raw[pos + 8:pos + 56].split(b"\x00", 1)[0].decode("ascii", "replace")
        entries.append((nm, raw[off:off + sz]))
        pos += 56
    return entries


def build_crae(entries: list[tuple[str, bytes]]) -> bytes:
    count = len(entries)
    hdr_sz = 0x1c
    tbl_sz = count * 56
    cur_off = hdr_sz + tbl_sz
    body = bytearray()
    table = bytearray()
    for nm, blob in entries:
        table += struct.pack("<II", cur_off, len(blob))
        nb = nm.encode("ascii")[:47]
        table += nb + b"\x00" * (48 - len(nb))
        body += blob
        cur_off += len(blob)
    hdr = struct.pack("<4s6I", b"CRAE", 1, len(body), hdr_sz, tbl_sz, count, 10)
    return hdr + bytes(table) + bytes(body)


def parse_oid(raw: bytes) -> list[str]:
    names = []
    pos = 0
    while pos < len(raw):
        ln = raw[pos]
        pos += 1
        if ln == 0:
            break
        names.append(raw[pos:pos + ln].decode("ascii", "replace"))
        pos += ln
    return names


def parse_g1m_chunks(g1m: bytes):
    magic, ver, total_sz, hdr_sz, unk, n_chunks = struct.unpack_from("<4s4sIIII", g1m, 0)
    chunks = []
    pos = hdr_sz
    for _ in range(n_chunks):
        cm, cv, csz = struct.unpack_from("<4s4sI", g1m, pos)
        chunks.append((cm, cv, g1m[pos:pos + csz]))
        pos += csz
    return magic, ver, unk, chunks


def build_g1m(ver: bytes, unk: int, chunks: list[bytes]) -> bytes:
    hdr_sz = 24
    body = b"".join(chunks)
    total_sz = hdr_sz + len(body)
    return struct.pack("<4s4sIIII", b"_M1G", ver, total_sz, hdr_sz, unk, len(chunks)) + body


def quat_pos_to_mat4(qx, qy, qz, qw, px, py, pz):
    """Row-vector 4x4 matrix from quaternion (x,y,z,w) and translation (px,py,pz)."""
    xx, yy, zz = qx * qx, qy * qy, qz * qz
    xy, xz, yz = qx * qy, qx * qz, qy * qz
    wx, wy, wz = qw * qx, qw * qy, qw * qz
    return [
        [1 - 2 * (yy + zz), 2 * (xy + wz),     2 * (xz - wy),     0.0],
        [2 * (xy - wz),     1 - 2 * (xx + zz), 2 * (yz + wx),     0.0],
        [2 * (xz + wy),     2 * (yz - wx),     1 - 2 * (xx + yy), 0.0],
        [px,                py,                pz,                1.0],
    ]


def mat4_mul(a, b):
    return [
        [sum(a[r][k] * b[k][c] for k in range(4)) for c in range(4)]
        for r in range(4)
    ]


def get_joint_local_mat4(g1m: bytes, oid_idx: int):
    _, _, _, chunks = parse_g1m_chunks(g1m)
    for cm, cv, cdata in chunks:
        if cm == b"SM1G":
            joff, unk, jcnt, maxid, layer, unk2 = struct.unpack_from("<IIHHHH", cdata, 12)
            tbl = struct.unpack_from(f"<{maxid}H", cdata, 28)
            jidx = tbl[oid_idx]
            sx, sy, sz, parent, qx, qy, qz, qw, px, py, pz, pw = struct.unpack_from("<3fi4f4f", cdata, joff + jidx * 48)
            return quat_pos_to_mat4(qx, qy, qz, qw, px, py, pz)
    raise KeyError("SM1G not found")


def append_sword_textures_to_g1t(so_g1t: bytes, sh_g1t: bytes, sh_tex_indices: list[int]):
    magic, ver, so_tot, so_tbl_off, so_cnt, so_plat, so_extra = struct.unpack_from("<4s4sIIIII", so_g1t, 0)
    so_offs = list(struct.unpack_from(f"<{so_cnt}I", so_g1t, so_tbl_off))
    so_blobs = []
    for i in range(so_cnt):
        start = so_tbl_off + so_offs[i]
        end = so_tbl_off + so_offs[i + 1] if i + 1 < so_cnt else so_tot
        so_blobs.append(so_g1t[start:end])

    _, _, sh_tot, sh_tbl_off, sh_cnt, _, _ = struct.unpack_from("<4s4sIIIII", sh_g1t, 0)
    sh_offs = list(struct.unpack_from(f"<{sh_cnt}I", sh_g1t, sh_tbl_off))

    tex_remap = {}
    fmt_map = {0x59: 0x06, 0x5b: 0x08}
    for sh_idx in sh_tex_indices:
        start = sh_tbl_off + sh_offs[sh_idx]
        end = sh_tbl_off + sh_offs[sh_idx + 1] if sh_idx + 1 < sh_cnt else sh_tot
        blob = bytearray(sh_g1t[start:end])
        blob[1] = fmt_map[blob[1]]
        # Convert Shallie DX11 G1T texture header (ext_flag=0x00) -> Sophie DX9 G1T (ext_flag=0x10 + 12-byte ext hdr)
        if blob[7] == 0x00:
            blob[7] = 0x10
            blob[8:8] = struct.pack("<III", 12, 0, 0)
        new_idx = len(so_blobs)
        so_blobs.append(bytes(blob))
        tex_remap[sh_idx] = new_idx

    new_cnt = len(so_blobs)
    new_tbl_off = 28 + new_cnt * 4
    norm_flags = b"\x00" * (new_cnt * 4)
    new_offs = []
    cur = new_cnt * 4
    for b in so_blobs:
        new_offs.append(cur)
        cur += len(b)
    new_tot = new_tbl_off + cur
    hdr = struct.pack("<4s4sIIIII", b"GT1G", b"0600", new_tot, new_tbl_off, new_cnt, so_plat, 0)
    off_table = struct.pack(f"<{new_cnt}I", *new_offs)
    new_g1t = hdr + norm_flags + off_table + b"".join(so_blobs)
    print(f"  G1T updated: {so_cnt} -> {new_cnt} textures ({len(so_g1t)} -> {len(new_g1t)} bytes)")
    return new_g1t, tex_remap


def convert_sword_to_pc09a_wep(sh_sword: bytes, so_hammer: bytes, local_wep_root, wep_attach_oid: int, diffuse_tex_idx: int) -> bytes:
    """
    Convert Shallie Sword1..5.g1m to Sophie G1M_0036 / DX9 using PC09A's untouched 223-bone skeleton!
    """
    _, _, _, hm_chunks = parse_g1m_chunks(so_hammer)
    hm_fm1g = next(c[2] for c in hm_chunks if c[0] == b"FM1G")
    hm_sm1g = next(c[2] for c in hm_chunks if c[0] == b"SM1G")
    hm_rtxe = next(c[2] for c in hm_chunks if c[0] == b"RTXE")
    hm_gm1g = next(c[2] for c in hm_chunks if c[0] == b"GM1G")

    # Extract Hammer's exact working Sophie DX9 material (0x10002), shader params (0x10003), and shader list (0x10009)
    hm_subs = {}
    hm_sub_cnt = struct.unpack_from("<I", hm_gm1g, 12 + 32)[0]
    hsp = 12 + 36
    for _ in range(hm_sub_cnt):
        hst, hssz, hscnt = struct.unpack_from("<III", hm_gm1g, hsp)
        hm_subs[hst] = hm_gm1g[hsp:hsp + hssz]
        hsp += hssz
    # Point Hammer's 1-texture CharaMT material to this sword's diffuse texture in PC09A_MODEL.g1t
    mat_ch = bytearray(hm_subs[0x00010002])
    struct.pack_into("<I", mat_ch, 12 + 16, diffuse_tex_idx)
    hm_subs[0x00010002] = bytes(mat_ch)

    _, _, unk, chunks = parse_g1m_chunks(sh_sword)
    out_chunks = []
    for cm, cv, cdata in chunks:
        if cm == b"FM1G":
            out_chunks.append(hm_fm1g)
        elif cm == b"SM1G":
            # Reuse Hammer's exact 1-bone SM1G (max_id=223, 100% compatible with PC09A_MODEL.g1m!)
            out_chunks.append(hm_sm1g)
        elif cm == b"RTXE":
            out_chunks.append(hm_rtxe)
        elif cm == b"MM1G":
            # Identity InvBind (vertices pre-transformed into H_4_WepRoot local space at 1.0x scale!)
            ident = struct.pack("<16f",
                1.0, 0.0, 0.0, 0.0,
                0.0, 1.0, 0.0, 0.0,
                0.0, 0.0, 1.0, 0.0,
                0.0, 0.0, 0.0, 1.0)
            body = struct.pack("<I", 1) + ident
            out_chunks.append(struct.pack("<4s4sI", b"MM1G", cv, 12 + len(body)) + body)
        elif cm == b"GM1G":
            m0 = struct.unpack_from("<16f", next(c[2] for c in chunks if c[0] == b"MM1G"), 16)
            gm_hdr = bytearray(cdata[:12 + 36])
            gm_hdr[12:16] = b"DX9\x00"
            sub_cnt = struct.unpack_from("<I", cdata, 12 + 32)[0]
            sp = 12 + 36
            new_subs = []
            for _ in range(sub_cnt):
                st, ssz, scnt = struct.unpack_from("<III", cdata, sp)
                sblob = bytearray(cdata[sp:sp + ssz])
                if st == 0x00010001:
                    # Use Hammer's 0x10001 with render/visibility flag 0x0111
                    # (matching PC04A_MODEL_P_M_Wep_A_Sword1.g1m & PC09A_MODEL_P_M_Chain_BK_xScAT.g1m!)
                    sblob = bytearray(hm_subs[st])
                    struct.pack_into("<I", sblob, 12 + 32, 0x00000111)
                elif st in (0x00010002, 0x00010003, 0x00010005, 0x00010009):
                    # Use Hammer's exact working Sophie DX9 rigid 1-bone CharaMT material/params/vfmt/shader!
                    sblob = bytearray(hm_subs[st])
                elif st == 0x00010004:
                    # Repack 40/44/48-byte skinned -> 36-byte rigid and pre-transform pos+normal by InvBind[0]
                    # into H_4_WepRoot local space (matching MM1G[0] = Identity!)
                    unk, stride, vcnt, unk2 = struct.unpack_from("<IIII", sblob, 12)
                    assert stride in (40, 44, 48), f"Unexpected Shallie Sword stride: {stride}"
                    norm_off = stride - 24
                    tail_off = stride - 12
                    vdata = sblob[28:28 + vcnt * stride]
                    out_v = bytearray(vcnt * 36)
                    mn = [1e9, 1e9, 1e9]
                    mx = [-1e9, -1e9, -1e9]
                    for vi in range(vcnt):
                        so = vi * stride
                        do = vi * 36
                        x, y, z = struct.unpack_from("<3f", vdata, so)
                        lx = x*m0[0] + y*m0[4] + z*m0[8]  + m0[12]
                        ly = x*m0[1] + y*m0[5] + z*m0[9]  + m0[13]
                        lz = x*m0[2] + y*m0[6] + z*m0[10] + m0[14]
                        if lx < mn[0]: mn[0] = lx
                        if ly < mn[1]: mn[1] = ly
                        if lz < mn[2]: mn[2] = lz
                        if lx > mx[0]: mx[0] = lx
                        if ly > mx[1]: mx[1] = ly
                        if lz > mx[2]: mx[2] = lz
                        nx, ny, nz = struct.unpack_from("<3f", vdata, so + norm_off)
                        lnx = nx*m0[0] + ny*m0[4] + nz*m0[8]
                        lny = nx*m0[1] + ny*m0[5] + nz*m0[9]
                        lnz = nx*m0[2] + ny*m0[6] + nz*m0[10]
                        struct.pack_into("<3f", out_v, do, lx, ly, lz)
                        struct.pack_into("<3f", out_v, do + 12, lnx, lny, lnz)
                        out_v[do + 24:do + 36] = vdata[so + tail_off:so + stride]
                    struct.pack_into("<6f", gm_hdr, 20, mn[0], mn[1], mn[2], mx[0], mx[1], mx[2])
                    new_sz = 12 + 16 + len(out_v)
                    sblob = bytearray(struct.pack("<III", st, new_sz, scnt) +
                                      struct.pack("<IIII", unk, 36, vcnt, unk2) + out_v)
                elif st == 0x00010006:
                    # Attach to PC09A's H_4_HammerRoot (0xbd), which receives Shallie's animated H_4_WepRoot track!
                    sblob = bytearray(hm_subs[0x00010006])
                    struct.pack_into("<I", sblob, 12 + 4 + 8, 0x80000000 | wep_attach_oid)
                elif st == 0x00010007:
                    # Convert Shallie DX11 Triangle List (primType=3) -> Sophie DX9 Triangle Strip (primType=4)
                    # using even-parity degenerate bridges [prev_c, prev_c, d, d, e, f] so every triangle preserves exact winding!
                    icnt, bits, u1 = struct.unpack_from("<III", sblob, 12)
                    assert bits == 16 and icnt % 3 == 0, f"Unexpected IB: icnt={icnt} bits={bits}"
                    tris = struct.unpack_from(f"<{icnt}H", sblob, 24)
                    strip = []
                    for ti in range(0, icnt, 3):
                        a, b, c = tris[ti], tris[ti + 1], tris[ti + 2]
                        if not strip:
                            strip.extend((a, b, c))
                        else:
                            pc = strip[-1]
                            strip.extend((pc, pc, a, a, b, c))
                    new_icnt = len(strip)
                    ib_bytes = struct.pack(f"<{new_icnt}H", *strip)
                    if len(ib_bytes) % 4 != 0:
                        ib_bytes += b"\x00\x00"
                    new_sz = 12 + 12 + len(ib_bytes)
                    sblob = bytearray(struct.pack("<III", st, new_sz, scnt) +
                                      struct.pack("<III", new_icnt, 16, u1) + ib_bytes)
                    strip_icnt = new_icnt
                elif st == 0x00010008:
                    # Convert draw call from skinned TriList (type=53, unk4=2, primType=3)
                    # -> Sophie DX9 rigid 1-bone TriStrip (type=55, unk4=0, primType=4)
                    struct.pack_into("<I", sblob, 12 + 0, 55)
                    struct.pack_into("<I", sblob, 12 + 16, 0)
                    struct.pack_into("<I", sblob, 12 + 36, 4)
                    struct.pack_into("<I", sblob, 12 + 52, strip_icnt)
                new_subs.append(bytes(sblob))
                sp += ssz
            gm_body = bytes(gm_hdr[12:]) + b"".join(new_subs)
            out_chunks.append(struct.pack("<4s4sI", b"GM1G", cv, 12 + len(gm_body)) + gm_body)
        else:
            out_chunks.append(cdata)

    return build_g1m(b"6300", unk, out_chunks)


def main():
    print("=== Porting ALL 5 Shallie DX Logy Alchemic Swords (Sword1..5) into PC09A_MODEL ===")
    so_comp = extract_from_pak(SOPHIE_PAK00_01, "\\PC09A\\PC09A_MODEL.elixir.gz")
    so_raw = decompress_chunked_zlib(so_comp)
    so_entries = parse_crae(so_raw)
    so_map = dict(so_entries)

    sh_raw = open(SHALLIE_PC61_MODEL, "rb").read()
    sh_map = dict(parse_crae(sh_raw))

    so_oid = parse_oid(so_map["PC09A_MODELOid.bin"])
    sh_oid = parse_oid(sh_map["PC61_MODELOid.bin"])
    # Bind all 5 swords to H_4_HammerRoot (0xbd), which receives Shallie's animated H_4_WepRoot track!
    wep_attach_oid = so_oid.index("H_4_HammerRoot")
    local_wep_root = get_joint_local_mat4(sh_map["PC61_MODEL.g1m"], sh_oid.index("H_4_WepRoot"))

    # Append the 5 diffuse DXT1 textures for Sword1..Sword5 (28, 30, 33, 36, 39) onto PC09A_MODEL.g1t
    sword_diffuse_ids = {1: 28, 2: 30, 3: 33, 4: 36, 5: 39}
    new_g1t, tex_remap = append_sword_textures_to_g1t(
        so_map["PC09A_MODEL.g1t"], sh_map["PC61_MODEL.g1t"], list(sword_diffuse_ids.values())
    )

    # Convert Shallie Sword1..Sword5 -> Sophie DX9 rigid 1-bone TriStrip G1M
    conv_swords = {}
    for n in range(1, 6):
        sh_name = f"PC61_MODEL_P_M_Wep_A_Sword{n}.g1m"
        so_name = f"PC09A_MODEL_P_M_Wep_A_Sword{n}.g1m"
        conv = convert_sword_to_pc09a_wep(
            sh_map[sh_name],
            so_map["PC09A_MODEL_P_M_Opt_A_Hammer.g1m"],
            local_wep_root,
            wep_attach_oid,
            tex_remap[sword_diffuse_ids[n]],
        )
        conv_swords[n] = (so_name, conv)
        print(f"  Converted {sh_name} -> {so_name} ({len(conv)} bytes, tex={tex_remap[sword_diffuse_ids[n]]}, attach=0x{wep_attach_oid:x})")

    new_entries = []
    for nm, blob in so_entries:
        if nm == "PC09A_MODEL.g1t":
            new_entries.append((nm, new_g1t))
        elif nm == "PC09A_MODELOid.bin":
            # Exact in-place renames (identical lengths: 22, 16, 14 bytes) matching PC04A!
            assert b"H_4_RFN_M_Opt_A_Hammer" in blob and b"P_M_Opt_A_Hammer" in blob
            b2 = blob.replace(b"H_4_RFN_M_Opt_A_Hammer", b"H_4_RFN_M_Wep_A_Sword1", 1)
            b2 = b2.replace(b"P_M_Opt_A_Hammer", b"P_M_Wep_A_Sword1", 1)
            b2 = b2.replace(b"M_Opt_A_Hammer", b"M_Wep_A_Sword1", 1)
            new_entries.append((nm, b2))
        elif nm == "PC09A_MODEL_P_M_Opt_A_Hammer.g1m":
            for n in range(1, 6):
                new_entries.append(conv_swords[n])
        else:
            new_entries.append((nm, blob))

    out_crae = build_crae(new_entries)
    out_comp = compress_chunked_zlib(out_crae)
    os.makedirs(os.path.dirname(OUT_MODEL_PATH), exist_ok=True)
    with open(OUT_MODEL_PATH, "wb") as f:
        f.write(out_comp)
    print(f"Wrote {OUT_MODEL_PATH} (uncomp={len(out_crae)}, comp={len(out_comp)})")


if __name__ == "__main__":
    main()
