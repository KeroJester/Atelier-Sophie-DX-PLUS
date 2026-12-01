#!/usr/bin/env python3
"""
Convert The Fallen Ruins (AREA_13_01 .. AREA_13_05) and its sky spheres
from Atelier Escha and Logy DX (DX11 / x64)
to Atelier Sophie DX (DX9 / Win32) VFS files:
  - Mods/PlayableLogy/VFS/PACK00_00/Data/Win32/Field/AREA_13_01..05/AREA_13_0X.elixir.gz
  - Mods/PlayableLogy/VFS/PACK00_00/Data/Win32/Field/AREA_13_01..05/AREA_13_0X_Obj.elixir.gz
  - Mods/PlayableLogy/VFS/PACK00_00/Data/Win32/Field/C_SPHERE/{set-a15_01_sphere,set-black}.elixir.gz
  - Mods/PlayableLogy/VFS/PACK01/Saves/field/AREA_13_01..05.xml
"""
import json
import os
import re
import struct
import zlib
from pathlib import Path
from xml.etree import ElementTree

from extract_fallen_ruins_gameplay import Executable, extract

SO_DIR = Path(__file__).resolve().parents[3]
EL_DIR = SO_DIR.with_name("Atelier Escha and Logy DX")
VFS_PAK00_00 = os.path.join(SO_DIR, "Mods", "PlayableLogy", "VFS", "PACK00_00", "Data", "Win32", "Field")
VFS_PAK01_FIELD = os.path.join(SO_DIR, "Mods", "PlayableLogy", "VFS", "PACK01", "Saves", "field")

# DX11 G1T format -> DX9 G1T format
G1T_FMT_DX11_TO_DX9 = {
    0x59: 0x06,  # DXT1
    0x5B: 0x08,  # DXT5
    0x5A: 0x07,  # DXT3
    0x00: 0x00,  # R8G8B8A8
    0x01: 0x01,  # B8G8R8A8
    0x06: 0x06,
    0x08: 0x08,
}


def decompress_elixir(data: bytes) -> bytes:
    if data[:4] == b"CRAE":
        return data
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


def parse_crae(raw: bytes) -> list[tuple[str, bytes]]:
    assert raw[:4] == b"CRAE", f"Not CRAE: {raw[:4]!r}"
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
    total_sz = cur_off
    hdr = b"CRAE" + struct.pack("<IIIIII", 1, total_sz, hdr_sz, 0x38, count, 1)
    return hdr + bytes(table) + bytes(body)


def convert_g1t_dx11_to_dx9(blob: bytes, add_ext10: bool = False) -> bytes:
    """Convert a GT1G0600 from platform 0x0a (DX11) to platform 0x00 (DX9)."""
    assert blob[:8] == b"GT1G0600", f"Unexpected G1T magic: {blob[:8]!r}"
    total_sz, tbl_off, tex_cnt, plat = struct.unpack_from("<IIII", blob, 8)
    extra_hdr_size = tbl_off - 0x18  # usually 4*tex_cnt (normal flags) + 0
    offsets = [struct.unpack_from("<I", blob, tbl_off + i * 4)[0] for i in range(tex_cnt)]

    # Split each texture entry
    tex_blobs = []
    for i in range(tex_cnt):
        start = tbl_off + offsets[i]
        end = tbl_off + offsets[i + 1] if i + 1 < tex_cnt else len(blob)
        tb = bytearray(blob[start:end])
        old_fmt = tb[1]
        if old_fmt not in G1T_FMT_DX11_TO_DX9:
            raise ValueError(f"Unknown G1T fmt 0x{old_fmt:02x}")
        tb[1] = G1T_FMT_DX11_TO_DX9[old_fmt]
        if add_ext10 and tb[7] == 0x00:
            # Add 12-byte DX9 extended header (0x0c, 0, 0) matching Sophie's field G1Ts
            tb[7] = 0x10
            tb[8:8] = struct.pack("<III", 12, 0, 0)
        tex_blobs.append(bytes(tb))

    # Rebuild G1T
    out = bytearray(blob[:tbl_off])
    struct.pack_into("<I", out, 20, 0x00)  # platform = 0x00 (DX9)
    new_off = tex_cnt * 4
    off_table = bytearray()
    data_body = bytearray()
    for tb in tex_blobs:
        off_table += struct.pack("<I", new_off)
        data_body += tb
        new_off += len(tb)
    out += off_table + data_body
    struct.pack_into("<I", out, 8, len(out))
    return bytes(out)


def convert_ktf_dx11_to_dx9(blob: bytes) -> bytes:
    """Convert KFTK0820 terrain file from DX11 (0x0a) to DX9 (0x00) in-place."""
    assert blob[:8] == b"KFTK0820", f"Unexpected KTF magic: {blob[:8]!r}"
    out = bytearray(blob)
    hdr = struct.unpack_from("<10I", out, 0)
    # 1. KTF platform field at +8: 0x0a -> 0x00
    struct.pack_into("<I", out, 8, 0x00)
    # 2. Embedded G1Ts at hdr[4] and hdr[5] (same size in-place, ext=0x02!)
    for idx in (4, 5):
        off = hdr[idx]
        if off and out[off:off + 8] == b"GT1G0600":
            g1t_sz = struct.unpack_from("<I", out, off + 8)[0]
            conv = convert_g1t_dx11_to_dx9(bytes(out[off:off + g1t_sz]), add_ext10=False)
            assert len(conv) == g1t_sz, f"KTF embedded G1T size changed: {len(conv)} != {g1t_sz}"
            out[off:off + g1t_sz] = conv
    # 3. Embedded KHM at hdr[7]: platform at +8: 0x0a -> 0x00
    khm_off = hdr[7]
    if khm_off and out[khm_off:khm_off + 8] == b"_MHK0100":
        struct.pack_into("<I", out, khm_off + 8, 0x00)
    return bytes(out)


def triangles_to_strip(indices):
    """Join independent triangles with degenerate indices, preserving winding."""
    strip = []
    for a, b, c in zip(indices[::3], indices[1::3], indices[2::3]):
        if strip:
            strip.extend((strip[-1], a))
            # A real triangle must start at an even index in the strip.
            if len(strip) % 2:
                strip.append(a)
        strip.extend((a, b, c))
    return strip


def convert_g1mg(blob: bytes) -> bytes:
    """Rebuild G1MG geometry in Sophie's strip format."""
    header = bytearray(blob[:48])
    pos = len(header)
    sections = {}
    for _ in range(struct.unpack_from("<I", header, 44)[0]):
        kind, size, count = struct.unpack_from("<III", blob, pos)
        assert size >= 12 and pos + size <= len(blob), "Invalid G1MG section size"
        sections[kind] = (count, blob[pos + 12:pos + size])
        pos += size
    assert pos == len(blob), "Unexpected data after G1MG sections"

    buffer_count, buffers = sections[0x10007]
    mesh_count, mesh_data = sections[0x10008]
    meshes = bytearray(mesh_data)
    assert len(meshes) == mesh_count * 56, "Unexpected G1MG submesh size"
    source_buffers = []
    pos = 0
    for _ in range(buffer_count):
        index_count, index_bits, flags = struct.unpack_from("<III", buffers, pos)
        index_code = {16: "H", 32: "I"}[index_bits]
        indices = struct.unpack_from(f"<{index_count}{index_code}", buffers, pos + 12)
        pos += 12 + index_count * (index_bits // 8)
        pos += -pos % 4
        source_buffers.append((index_bits, flags, index_code, indices))
    assert pos == len(buffers), "Unexpected data after G1MG index buffers"
    rebuilt_buffers = [[] for _ in source_buffers]
    for pos in range(0, len(meshes), 56):
        buffer_id, = struct.unpack_from("<I", meshes, pos + 28)
        assert buffer_id < buffer_count, "Invalid G1MG index buffer reference"
        indices = source_buffers[buffer_id][3]
        rebuilt_indices = rebuilt_buffers[buffer_id]
        primitive, _, _, start, count = struct.unpack_from("<5I", meshes, pos + 36)
        assert start + count <= len(indices), "Submesh exceeds its index buffer"
        submesh_indices = indices[start:start + count]
        if primitive == 3:
            assert count % 3 == 0, "Incomplete triangle in G1MG index buffer"
            submesh_indices = triangles_to_strip(submesh_indices)
            struct.pack_into("<I", meshes, pos + 36, 4)
        else:
            assert primitive == 4, f"Unexpected G1MG primitive {primitive}"
        struct.pack_into("<II", meshes, pos + 48, len(rebuilt_indices), len(submesh_indices))
        rebuilt_indices.extend(submesh_indices)

    packed = bytearray()
    for (index_bits, flags, index_code, _), indices in zip(source_buffers, rebuilt_buffers):
        packed += struct.pack(f"<III{len(indices)}{index_code}",
                              len(indices), index_bits, flags, *indices)
        packed += bytes(-len(packed) % 4)
    sections[0x10007] = (buffer_count, packed)
    sections[0x10008] = (mesh_count, meshes)
    out = header
    out[12:16] = b"DX9\x00"
    for kind, (count, payload) in sections.items():
        out += struct.pack("<III", kind, 12 + len(payload), count) + payload
    struct.pack_into("<I", out, 8, len(out))
    return bytes(out)


def convert_g1m_dx11_to_dx9(blob: bytes) -> bytes:
    """Convert static prop/sky G1M from DX11 to DX9."""
    assert blob[:8] == b"_M1G7300", f"Unexpected G1M magic: {blob[:8]!r}"
    pos = struct.unpack_from("<I", blob, 12)[0]
    out = bytearray(blob[:pos])
    for _ in range(struct.unpack_from("<I", blob, 20)[0]):
        magic, _, size = struct.unpack_from("<4s4sI", blob, pos)
        assert size >= 12 and pos + size <= len(blob), "Invalid G1M chunk size"
        chunk = blob[pos:pos + size]
        if magic == b"GM1G" and chunk[12:16] == b"DX11":
            chunk = convert_g1mg(chunk)
        out += chunk
        pos += size
    assert pos == len(blob), "Unexpected data after G1M chunks"
    struct.pack_into("<I", out, 8, len(out))
    return bytes(out)


def sophie_prop_name(name: str) -> str:
    # Sophie selects its alpha-test pass from the field prop name.
    if name.startswith((
        "obj-bg09_tree", "obj-bg09_flower_",
        "obj-a15_17flower_", "obj-a15_17brassbl_",
    )):
        return name.replace("obj-", "obj-_xScAT_", 1)
    return name


def convert_opl2_el_to_sophie(blob: bytes) -> bytes:
    """Convert E&L .opl2 (5 object slots per model) -> Sophie .opl2 (6 object slots per model)."""
    cnt = struct.unpack_from("<I", blob, 0)[0]
    pos = 4
    out = bytearray(struct.pack("<I", cnt))
    for _ in range(cnt):
        slen = struct.unpack_from("<I", blob, pos)[0]
        pos += 4
        name_bytes = sophie_prop_name(blob[pos:pos + slen].decode("ascii")).encode("ascii")
        pos += slen
        slots5 = struct.unpack_from("<5i", blob, pos)
        pos += 20
        # Re-index slot indices from 5-per-object -> 6-per-object, and append 6th slot (-1)
        slots6 = [((s // 5) * 6 + (s % 5)) if s >= 0 else -1 for s in slots5] + [-1]
        icnt = struct.unpack_from("<I", blob, pos)[0]
        pos += 4
        out += struct.pack("<I", len(name_bytes)) + name_bytes
        out += struct.pack("<6iI", *slots6, icnt)
        for _ in range(icnt):
            hdr48 = blob[pos:pos + 48]
            pos += 48
            tlen = struct.unpack_from("<I", blob, pos)[0]
            pos += 4
            tag_bytes = blob[pos:pos + tlen]
            pos += tlen
            tail32 = blob[pos:pos + 32]
            pos += 32
            out += hdr48 + struct.pack("<I", tlen) + tag_bytes + tail32
    # Copy trailing 4-byte EOF marker (0x00000000)
    out += blob[pos:]
    assert len(blob) - pos == 4, f"Unexpected OPL2 trailing bytes: {len(blob) - pos}"
    return bytes(out)


def read_sophie_pak01(name: str) -> bytes:
    pak = os.path.join(SO_DIR, "PACK01.PAK")
    with open(pak, "rb") as f:
        ver, count, hdr, flags = struct.unpack("<IIII", f.read(16))
        base = 16 + count * 160
        for _ in range(count):
            en = bytearray(f.read(128))
            sz = struct.unpack("<I", f.read(4))[0]
            key = f.read(20)
            ro, ef = struct.unpack("<II", f.read(8))
            for i in range(128):
                en[i] ^= key[i % 20]
            if en.split(b"\x00", 1)[0].decode("ascii", "replace") == name:
                pos = f.tell()
                f.seek(base + ro)
                d = bytearray(f.read(sz))
                for i in range(sz):
                    d[i] ^= key[i % 20]
                f.seek(pos)
                return bytes(d)
    raise FileNotFoundError(name)


def _normalize_hdr_vec(m):
    """E&L point lights use HDR values up to ~10; Sophie expects <= 1.0. Rescale RGB only."""
    vals = [float(x) for x in m.group(2).split(",")]
    mx = max(vals[:3])
    if mx > 1.0:
        vals[:3] = [v / mx for v in vals[:3]]
        vals[3:] = [min(v, 1.0) for v in vals[3:]]
    return f'{m.group(1)}="{", ".join(f"{v:.3f}" for v in vals)}"'


def port_field_xml(el_xml: str) -> str:
    """Import the scene camera and lighting into Sophie's field XML structure."""
    tpl = read_sophie_pak01("\\Saves\\field\\S02_WOOD_01.xml").decode("utf-8-sig")
    tpl = tpl.replace('encoding="SHIFT_JIS"', 'encoding="UTF-8"', 1)
    source = ElementTree.fromstring(el_xml)
    target = ElementTree.fromstring(tpl)

    def grab(pat):
        m = re.search(pat, el_xml, re.S)
        return m.group(0) if m else None

    el_fog = grab(r"<fog\b[^>]*/>")
    el_light = grab(r"<light\b.*?</light>")
    el_sphere = grab(r"<sphere\b[^>]*/>")
    el_hdr = grab(r"<hdr\b[^>]*/>")
    el_cs = grab(r"<chara_shader\b[^>]*/>")

    if el_light:
        el_light = re.sub(r'\b(color|ambient)="([^"]+)"', _normalize_hdr_vec, el_light)
    if el_fog:
        el_fog = re.sub(r'\b(mieRGB|rayleighRGB)="([^"]+)"', _normalize_hdr_vec, el_fog)

    def sub(pat, repl, text):
        if repl is None:
            return text
        return re.sub(pat, lambda _m: repl, text, count=1, flags=re.S)

    for tag in ("camera", "cameraV"):
        camera = target.find(tag)
        source_camera = source.find(tag)
        if source_camera is None:
            source_camera = source.find("camera")
        defaults = camera.find("area/point").attrib
        camera.attrib.update(source_camera.attrib)
        # The source uses position-dependent authored camera angles.
        camera.set("free_camera", "false")
        for area in list(camera):
            camera.remove(area)
        for area in source_camera.findall("area"):
            new_area = ElementTree.SubElement(camera, "area", area.attrib)
            for point in area.findall("point"):
                new_point = ElementTree.SubElement(new_area, "point", defaults)
                new_point.attrib.update(point.attrib)
    ElementTree.indent(target, space="\t")
    out = '<?xml version="1.0" encoding="UTF-8"?>\n' + ElementTree.tostring(target, encoding="unicode")
    out = sub(r"<fog\b[^>]*/>", el_fog, out)
    out = sub(r"<light\b.*?</light>", el_light, out)
    out = sub(r"<sphere\b[^>]*/>", el_sphere, out)
    out = sub(r"<hdr\b[^>]*/>", el_hdr, out)
    out = sub(r"<chara_shader\b[^>]*/>", el_cs, out)
    ElementTree.fromstring(out.encode("utf-8"))
    return out


def convert_area_archives(source: Path, area_name: str):
    src_dir = source / "Data" / "x64" / "Field" / area_name

    # 1. Main field archive (AREA_13_0X.elixir.gz)
    src_main = os.path.join(src_dir, f"{area_name}.elixir.gz")
    entries = parse_crae(decompress_elixir(open(src_main, "rb").read()))
    new_entries = []
    col_blob = None
    for nm, blob in entries:
        if nm.endswith(".ktf"):
            blob = convert_ktf_dx11_to_dx9(blob)
        elif nm.endswith("_pat.g1t"):
            blob = convert_g1t_dx11_to_dx9(blob, add_ext10=False)
        elif nm.endswith(".g1t"):
            blob = convert_g1t_dx11_to_dx9(blob, add_ext10=True)
        elif nm.endswith(".opl2"):
            blob = convert_opl2_el_to_sophie(blob)
        elif nm.endswith(".khm"):
            b = bytearray(blob)
            if b[:8] == b"_MHK0100":
                struct.pack_into("<I", b, 8, 0x00)
            blob = bytes(b)
        elif nm.endswith("_col.g1co"):
            col_blob = blob
        new_entries.append((nm, blob))

    # Sophie fields have 9 entries: append dummy + _colchara.g1co (duplicate of _col.g1co)
    if len(new_entries) == 7 and col_blob is not None:
        new_entries.append(("dummy", b""))
        new_entries.append((f"{area_name}_colchara.g1co", col_blob))

    out_main = compress_chunked_zlib(build_crae(new_entries))

    # 2. Prop objects archive (AREA_13_0X_Obj.elixir.gz)
    # E&L has 5 entries per object; Sophie expects 6 entries per object (insert 1 extra dummy per group)
    src_obj = os.path.join(src_dir, f"{area_name}_Obj.elixir.gz")
    obj_entries = parse_crae(decompress_elixir(open(src_obj, "rb").read()))
    assert len(obj_entries) % 5 == 0, f"{area_name}_Obj entry count {len(obj_entries)} not divisible by 5"
    new_obj_entries = []
    n_g1m = 0
    for i in range(0, len(obj_entries), 5):
        group = obj_entries[i:i + 5]
        for nm, blob in group:
            if nm.endswith(".g1m"):
                blob = convert_g1m_dx11_to_dx9(blob)
                n_g1m += 1
            elif nm.endswith(".g1t"):
                blob = convert_g1t_dx11_to_dx9(blob, add_ext10=True)
            new_obj_entries.append((sophie_prop_name(nm), blob))
        new_obj_entries.append(("dummy", b""))

    out_obj = compress_chunked_zlib(build_crae(new_obj_entries))
    print(f"  [OK] {area_name}: main={len(out_main):,} B ({len(new_entries)} entries), obj={len(out_obj):,} B ({n_g1m} props, {len(new_obj_entries)} slots)")
    return {f"{area_name}.elixir.gz": out_main, f"{area_name}_Obj.elixir.gz": out_obj}


def convert_area(area_name: str):
    archives = convert_area_archives(EL_DIR, area_name)
    dst_dir = Path(VFS_PAK00_00) / area_name
    dst_dir.mkdir(parents=True, exist_ok=True)
    for filename, data in archives.items():
        (dst_dir / filename).write_bytes(data)

    # 3. Field XML (Saves/field/AREA_13_0X.xml) built from Sophie's own template
    os.makedirs(VFS_PAK01_FIELD, exist_ok=True)
    src_xml = os.path.join(EL_DIR, "Saves", "field", f"{area_name}.xml")
    raw_xml = Path(src_xml).read_bytes()
    xml_start = raw_xml.index(b"<?xml")
    out_xml = port_field_xml(raw_xml[xml_start:].decode("utf-8"))
    Path(VFS_PAK01_FIELD, f"{area_name}.xml").write_text(out_xml, encoding="utf-8-sig")


def convert_sky_sphere(sky_name: str):
    src = os.path.join(EL_DIR, "Data", "x64", "Field", "C_SPHERE", sky_name)
    dst_dir = os.path.join(VFS_PAK00_00, "C_SPHERE")
    os.makedirs(dst_dir, exist_ok=True)
    entries = parse_crae(decompress_elixir(open(src, "rb").read()))
    new_entries = []
    for nm, blob in entries:
        if nm.endswith(".g1m"):
            blob = convert_g1m_dx11_to_dx9(blob)
        elif nm.endswith(".g1t"):
            blob = convert_g1t_dx11_to_dx9(blob, add_ext10=True)
        new_entries.append((nm, blob))
    out = compress_chunked_zlib(build_crae(new_entries))
    dst = os.path.join(dst_dir, sky_name)
    open(dst, "wb").write(out)
    print(f"  [OK] Sky {sky_name}: {len(out):,} B ({len(new_entries)} entries)")


def write_transition_header(gameplay, header_path):
    def vector(values):
        return "{" + ", ".join(f"{value:.3f}f" for value in values) + "}"

    names = [
        "    {" + ", ".join(json.dumps(area[key]) for key in ("display_name", "alternate_display_name")) + "},"
        for area in gameplay.values()
    ]
    rows = []
    for index, area in enumerate(gameplay.values()):
        for link in area["transitions"]:
            destination = int(link["destination"].rsplit("_", 1)[1]) - 1
            rows.append(
                f"    {{{index}, {destination}, {link['trigger_yaw_degrees']:.3f}f, "
                f"{vector(link['trigger_xyz'])}, {vector(link['trigger_size_xyz'])}, "
                f"{vector(link['prompt_size_xyz'])}, "
                f"{link['spawn_yaw_degrees']:.3f}f, {vector(link['spawn_xyz'])}}},"
            )
    header_path.write_text(
        "// Generated by tools/build_fallen_ruins.py.\n"
        "static constexpr const char* kFallenRuinsDisplayNames[][2] = {\n"
        + "\n".join(names) + "\n};\n\n"
        "static constexpr FallenRuinsTransition kFallenRuinsTransitions[] = {\n"
        + "\n".join(rows) + "\n};\n",
        encoding="utf-8",
    )


def main():
    gameplay = extract(Executable(EL_DIR / "Atelier_Escha_and_Logy.exe"))
    print("Building Fallen Ruins (AREA_13_01 .. AREA_13_05) for Atelier Sophie DX...")
    for i in range(1, 6):
        convert_area(f"AREA_13_0{i}")
    convert_sky_sphere("set-a15_01_sphere.elixir.gz")
    convert_sky_sphere("set-black.elixir.gz")
    gameplay_path = Path(__file__).resolve().parents[1] / "fallen_ruins_gameplay.json"
    gameplay_path.write_text(json.dumps(gameplay, indent=2) + "\n", encoding="utf-8")
    write_transition_header(gameplay, gameplay_path.parent / "src" / "FallenRuinsTransitions.h")
    print(f"  [OK] {gameplay_path.name}: display names, spawns, transitions, gathering pools and BGM")
    print("Done!")


if __name__ == "__main__":
    main()
