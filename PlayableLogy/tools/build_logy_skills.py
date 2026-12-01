#!/usr/bin/env python3
"""
Convert Atelier Shallie DX Logy (PC61 / PARTY_LOGY) battle skill scripts (.ebd)
into Atelier Sophie DX (PC09A / PARTY_LOGIX) battle skill scripts, preserving
Logy's authentic Shallie hit timings, camera choreography, VFX, and animation Divs.
"""
import os
import struct

SHALLIE_SKILL_DIR = "/home/justin/.local/share/Steam/steamapps/common/Atelier Shallie DX/Event/skill"
SOPHIE_OUT_DIR = "/home/justin/.local/share/Steam/steamapps/common/Atelier Sophie DX/Mods/PlayableLogy/VFS/PACK01/Event/skill"

# Exact MOTION_* enum mapping verified from Atelier_Shallie_EN.exe & Atelier_Sophie_DX.exe
SHALLIE_TO_SOPHIE_MOTION = {
    0x00: 0x00,  # WAIT
    0x01: 0x01,  # PINCH
    0x02: 0x02,  # BREAK
    0x03: 0x03,  # GUARD
    0x04: 0x04,  # DAMAGE_S -> DAMAGE
    0x05: 0x04,  # DAMAGE_L -> DAMAGE
    0x06: 0x05,  # DOWN
    0x07: 0x06,  # DOWN_LOOP
    0x08: 0x07,  # STANDUP
    0x09: 0x08,  # CHANGE_IN -> B_RUN
    0x0a: 0x08,  # CHANGE_OUT -> B_RUN
    0x0b: 0x08,  # B_RUN
    0x0c: 0x0b,  # B_APPEAR
    0x0d: 0x0c,  # B_DEAD
    0x0e: 0x0d,  # ATTACK00
    0x0f: 0x0e,  # ATTACK01
    0x10: 0x0f,  # ATTACK02
    0x11: 0x10,  # ATTACK03
    0x12: 0x11,  # ATTACK04
    0x13: 0x12,  # ATTACK05
    0x14: 0x13,  # ATTACK06
    0x15: 0x14,  # ATTACK07
    0x16: 0x15,  # S_ATTACK
    0x17: 0x16,  # S_GUARD -> S_GUARD_1
    0x18: 0x1d,  # EX1
    0x19: 0x1e,  # EX2
    0x1a: 0x1f,  # EX3
    0x1b: 0x20,  # EX4
    0x1c: 0x21,  # EX5
    0x1d: 0x22,  # EX6
    0x1e: 0x23,  # EX7
    0x1f: 0x24,  # EX8
    0x20: 0x25,  # EX9
    0x21: 0x26,  # EX10
    0x22: 0x09,  # WIN_ACTION
    0x23: 0x0a,  # LVUP
    0x2f: 0x27,  # ITEMUSE00
    0x30: 0x28,  # ITEMUSE01
    0x31: 0x29,  # ITEMUSE02
    0x32: 0x2a,  # ITEMUSE03
    0x33: 0x2b,  # ITEMUSE04
    0x34: 0x2c,  # ITEMUSE05
    0x35: 0x2d,  # ITEMUSE06
    0x36: 0x2e,  # ITEMUSE07
}

SOPHIE_DUMMY_CHARA_ID = 593  # CHARA_E3D_COMMON_ITEM_DUMMY_01
EBD_TAIL = bytes.fromhex("01000000010000000000007f0100000000000000")


def parse_ebd(data: bytes):
    pos = 0
    n_threads = struct.unpack_from("<I", data, pos)[0]
    pos += 4
    threads = []
    for _ in range(n_threads):
        unk = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        l1 = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        s1 = data[pos:pos + l1]
        pos += l1
        l2 = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        s2 = data[pos:pos + l2]
        pos += l2
        wc = struct.unpack_from("<I", data, pos)[0]
        pos += 4
        words = list(struct.unpack_from(f"<{wc}I", data, pos))
        pos += wc * 4
        threads.append((unk, s1, s2, words))
    tail = data[pos:]
    return threads, tail


def build_ebd(threads, tail=EBD_TAIL) -> bytes:
    out = bytearray()
    out += struct.pack("<I", len(threads))
    for unk, s1, s2, words in threads:
        out += struct.pack("<I", unk)
        out += struct.pack("<I", len(s1)) + s1
        out += struct.pack("<I", len(s2)) + s2
        out += struct.pack("<I", len(words))
        out += struct.pack(f"<{len(words)}I", *words)
    out += tail
    return bytes(out)


def split_cmds(words):
    """Split a flat word list into [opcode, arg0, arg1, ...] commands."""
    cmds = []
    cur = []
    for w in words:
        if 0x70000000 <= w <= 0x7fffffff:
            if cur:
                cmds.append(cur)
            cur = [w]
        else:
            cur.append(w)
    if cur:
        cmds.append(cur)
    return cmds


def convert_words_shallie_to_sophie(words):
    cmds = split_cmds(words)
    out = []
    for cmd in cmds:
        op = cmd[0]
        # Remap motion IDs in 0x73000005 <actor> <motionId> <divIdx> <blend>
        if op == 0x73000005 and len(cmd) >= 4:
            old_m = cmd[2]
            cmd[2] = SHALLIE_TO_SOPHIE_MOTION.get(old_m, old_m)
        # Remap dummy actor IDs in 0x72000004 <slot> <charaId>
        elif op == 0x72000004 and len(cmd) >= 3:
            cmd[2] = SOPHIE_DUMMY_CHARA_ID
        # Skip the 2 Shallie-only opcodes not present in Sophie if encountered
        elif op in (0x7300004e, 0x75000020):
            continue
        out.extend(cmd)
    return out


def convert_ebd_file(src_name: str, dst_names: list[str]):
    src_path = os.path.join(SHALLIE_SKILL_DIR, src_name)
    threads, tail = parse_ebd(open(src_path, "rb").read())
    new_threads = []
    for unk, s1, s2, words in threads:
        new_threads.append((unk, s1, s2, convert_words_shallie_to_sophie(words)))
    blob = build_ebd(new_threads, tail)
    for dst_name in dst_names:
        dst_path = os.path.join(SOPHIE_OUT_DIR, dst_name)
        with open(dst_path, "wb") as f:
            f.write(blob)
        print(f"  Converted {src_name:28s} -> {dst_name:28s} ({len(blob):6d} bytes)")


def make_thread(name_str: str, words: list[int]):
    s1 = name_str.encode("cp932") + b"\x00"
    s2 = b"\x90\xe0\x96\xbe\x00"  # "説明\0"
    return (0, s1, s2, words)


def build_normal_attack_suite():
    """
    Build Sophie's 5-part normal attack suite (_60 move, _61 first hit, _62 loop,
    _63 finisher, _64 return) directly from Shallie's Skill_PARTY_LOGY_0.ebd
    using Logy's authentic ATTACK00 Div0..Div8 timings, Shallie camera, and VFX!
    """
    src_path = os.path.join(SHALLIE_SKILL_DIR, "Skill_PARTY_LOGY_0.ebd")
    threads, _ = parse_ebd(open(src_path, "rb").read())

    # Extract Logy's authentic camera & hit VFX commands from Skill_PARTY_LOGY_0.ebd
    t2_cam = convert_words_shallie_to_sophie(threads[2][3])[:-1]  # strip 7f000000
    t4_cam = convert_words_shallie_to_sophie(threads[4][3])[:-1]  # strip 7f000000
    t6_hit_cmds = split_cmds(convert_words_shallie_to_sophie(threads[6][3]))
    # Keep VFX, SE, hit trigger (73000001), wait (73000003), facial (73000002) from T6
    hit_vfx_and_dmg = []
    for c in t6_hit_cmds:
        if c[0] in (0x73000002, 0x73000063, 0x73000026, 0x73000001, 0x73000003):
            hit_vfx_and_dmg.extend(c)

    # _60: Approach + Logy's Shallie camera framing
    t0_60 = make_thread("name", [
        0x77000001, 1,
        0x77000001, 2,
        0x70000003, 0x2710,
        0x7f000000,
    ])
    t1_60 = make_thread("移動", [
        # Step SE
        0x73000063, 0x2710, 0x40, 0, 0x14, 0x1900, 0,
        # Position near target & face target (matching Sophie _60 layout)
        0x73000004, 0x2710, 5, 0x2711, 0x0a, 0, 0, 0x1f4,
        0x73000018, 0x2710, 1, 0x2711, 1, 0, 0, 0,
        # Play B_RUN (0x08) Div0 while dashing into melee range
        0x73000005, 0x2710, 0x08, 0, 0x12c,
        0x73000012, 0x2710, 5, 0x2711, 0x0a, 0, 0, 0x96, 0, 4, 0x46, 0,
        0x73000015, 0x2710, 0x18,
        0x7f000000,
    ])
    t2_60 = make_thread("name", t2_cam + t4_cam + [0x7f000000])
    blob_60 = build_ebd([t0_60, t1_60, t2_60])
    with open(os.path.join(SOPHIE_OUT_DIR, "Skill_PARTY_LOGIX_60.ebd"), "wb") as f:
        f.write(blob_60)
    print(f"  Built     Skill_PARTY_LOGIX_60.ebd (Move + Shallie Camera, {len(blob_60)} bytes)")

    # _61: First hit — ATTACK00 (0x0d) Div1 -> Div2 -> Div3 -> Div4 (HIT + VFX) -> Div5 -> Div6
    t0_61 = make_thread("name", [
        0x77000001, 1,
        0x70000003, 0x2710,
        0x7f000000,
    ])
    t1_61 = make_thread("初撃", [
        # Wind-up Div1 (frames 3..6)
        0x73000005, 0x2710, 0x0d, 1, 0x64,
        0x73000002, 0x2710, 0x21, 0x0a,
        0x73000006, 0x2710,
        # Swing Div3 (frames 18..30) at 140% speed for crisp Sophie pacing
        0x73000063, 0x2710, 0x11, 0, 0x46, 0x1900, 0x7d0,
        0x73000005, 0x2710, 0x0d, 3, 0,
        0x73000009, 0x2710, 0x8c,
        0x73000006, 0x2710,
        # Impact Div4 (frames 31..33) + Shallie HIT trigger, slash VFX & SE!
        0x73000005, 0x2710, 0x0d, 4, 0,
        *hit_vfx_and_dmg,
        0x73000006, 0x2710,
        # Follow-through Div5 (33..36) + Div6 (36..49)
        0x73000005, 0x2710, 0x0d, 5, 0,
        0x73000006, 0x2710,
        0x73000005, 0x2710, 0x0d, 6, 0x0a,
        0x73000009, 0x2710, 0x78,
        0x73000006, 0x2710,
        0x7f000000,
    ])
    blob_61 = build_ebd([t0_61, t1_61])
    with open(os.path.join(SOPHIE_OUT_DIR, "Skill_PARTY_LOGIX_61.ebd"), "wb") as f:
        f.write(blob_61)
    print(f"  Built     Skill_PARTY_LOGIX_61.ebd (First Hit + Shallie VFX/Timing, {len(blob_61)} bytes)")

    # _62: Chain combo loop hit — fast ATTACK00 Div3 -> Div4 (HIT) -> Div5
    loop_hit = []
    for c in t6_hit_cmds:
        if c[0] == 0x73000001:
            # Lower damage weight for chain loop hit (matches Sophie _62)
            c2 = list(c)
            c2[-1] = 0x19
            loop_hit.extend(c2)
        elif c[0] in (0x73000063, 0x73000026):
            if c[0] == 0x73000063 or (len(c) > 4 and c[4] in (0xdb, 0x79, 0x82, 0x38, 0x4e)):
                loop_hit.extend(c)
    t0_62 = make_thread("name", [0x77000001, 1, 0x70000003, 0x2710, 0x7f000000])
    t1_62 = make_thread("ループ", [
        0x73000005, 0x2710, 0x0d, 3, 0,
        0x73000009, 0x2710, 0xb4,
        0x73000006, 0x2710,
        0x73000005, 0x2710, 0x0d, 4, 0,
        *loop_hit,
        0x73000006, 0x2710,
        0x73000005, 0x2710, 0x0d, 5, 0,
        0x73000006, 0x2710,
        0x7f000000,
    ])
    blob_62 = build_ebd([t0_62, t1_62])
    with open(os.path.join(SOPHIE_OUT_DIR, "Skill_PARTY_LOGIX_62.ebd"), "wb") as f:
        f.write(blob_62)
    print(f"  Built     Skill_PARTY_LOGIX_62.ebd (Chain Loop Hit, {len(blob_62)} bytes)")

    # _63: Chain combo finisher — ATTACK00 Div3 -> Div4 (Full HIT + VFX) -> Div5 -> Div6
    t0_63 = make_thread("name", [0x77000001, 1, 0x70000003, 0x2710, 0x7f000000])
    t1_63 = make_thread("締め攻撃", [
        0x73000005, 0x2710, 0x0d, 3, 0,
        0x73000009, 0x2710, 0x78,
        0x73000006, 0x2710,
        0x73000005, 0x2710, 0x0d, 4, 0,
        *hit_vfx_and_dmg,
        0x73000006, 0x2710,
        0x73000005, 0x2710, 0x0d, 5, 0,
        0x73000006, 0x2710,
        0x73000005, 0x2710, 0x0d, 6, 0x0a,
        0x73000006, 0x2710,
        0x7f000000,
    ])
    blob_63 = build_ebd([t0_63, t1_63])
    with open(os.path.join(SOPHIE_OUT_DIR, "Skill_PARTY_LOGIX_63.ebd"), "wb") as f:
        f.write(blob_63)
    print(f"  Built     Skill_PARTY_LOGIX_63.ebd (Chain Finisher, {len(blob_63)} bytes)")

    # _64: Return — ATTACK00 Div7 (jump back) -> Div8 (land) -> WAIT (0x00)
    t0_64 = make_thread("name", [0x77000001, 1, 0x70000003, 0x2710, 0x7f000000])
    t1_64 = make_thread("戻る", [
        0x73000063, 0x2710, 0x41, 0, 0x14, 0x1900, 0xbb8,
        0x73000005, 0x2710, 0x0d, 7, 0x64,
        0x73000012, 0x2710, 5, 0x2710, 1, 0, 0, 0xfffffc7c, 0, 4, 0x14, 0xffffffce,
        0x73000015, 0x2710, 0x0f,
        0x73000005, 0x2710, 0x0d, 8, 0,
        0x73000006, 0x2710,
        0x73000013, 0x2710,
        0x73000005, 0x2710, 0x00, 0, 0,
        0x7f000000,
    ])
    blob_64 = build_ebd([t0_64, t1_64])
    with open(os.path.join(SOPHIE_OUT_DIR, "Skill_PARTY_LOGIX_64.ebd"), "wb") as f:
        f.write(blob_64)
    print(f"  Built     Skill_PARTY_LOGIX_64.ebd (Return, {len(blob_64)} bytes)")


def main():
    os.makedirs(SOPHIE_OUT_DIR, exist_ok=True)
    print("=== Building Logy Normal Attack Suite (_60.._64) ===")
    build_normal_attack_suite()

    print("\n=== Converting Shallie Logy Skill, Support, Special, Victory & LvUp Scripts ===")
    mapping = [
        # Skill 1 (Blitz Core / Alchemic Slash — 37 camera cmds!)
        ("Skill_PARTY_LOGY_1.ebd", ["Skill_PARTY_LOGIX_2.ebd", "Skill_PARTY_LOGIX_3.ebd"]),
        # Skill 2 (Sword wave / slide — 18 camera cmds!)
        ("Skill_PARTY_LOGY_2.ebd", ["Skill_PARTY_LOGIX_4.ebd", "Skill_PARTY_LOGIX_5.ebd"]),
        # Skill 3 (Buff — 14 camera cmds!)
        ("Skill_PARTY_LOGY_4.ebd", ["Skill_PARTY_LOGIX_6.ebd", "Skill_PARTY_LOGIX_7.ebd"]),
        # Skill 4 (Heavy 6-hit combo — 39 camera cmds!)
        ("Skill_PARTY_LOGY_3.ebd", ["Skill_PARTY_LOGIX_8.ebd", "Skill_PARTY_LOGIX_9.ebd"]),
        # Support Attack (3-hit — 13 camera cmds!)
        ("Skill_PARTY_LOGY_18.ebd", ["Skill_PARTY_LOGIX_14.ebd", "Skill_PARTY_LOGIX_15.ebd"]),
        # Support Guard (15 camera cmds!)
        ("Skill_PARTY_LOGY_20.ebd", ["Skill_PARTY_LOGIX_16.ebd", "Skill_PARTY_LOGIX_17.ebd"]),
        # Special Attack (8-hit — 44 camera cmds!)
        ("Skill_PARTY_LOGY_30.ebd", ["Skill_PARTY_LOGIX_24.ebd", "Skill_PARTY_LOGIX_25.ebd"]),
        # Victory & Level Up
        ("Skill_PARTY_LOGY_33.ebd", ["Skill_PARTY_LOGIX_50.ebd"]),
        ("Skill_PARTY_LOGY_34.ebd", ["Skill_PARTY_LOGIX_51.ebd"]),
    ]
    for src, dsts in mapping:
        convert_ebd_file(src, dsts)

    print("\nDone! Generated scripts in:", SOPHIE_OUT_DIR)


if __name__ == "__main__":
    main()
