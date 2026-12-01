#!/usr/bin/env python3
"""Plan the additive battle-table relocation from a decrypted Sophie .text dump.

Sophie's code is encrypted on disk. `DumpDecryptedText = 1` writes the
decrypted section to `Mods/SophieText.bin` at game-ready. This tool splices
that dump into a scratch copy of the executable, disassembles all of it, and
records:

* every RIP-relative instruction that addresses one of the eleven battle
  tables, either at its base or exactly at its end (loop-end pointers);
* every compare against a table's size or size - 1. A compare is patched
  when its function (bounded by int3 padding) also addresses a table of
  the same family, or when it is a bare `cmp; setcc; ret` validity test.
  Other compares guard fixed-size per-monster arrays (save data, library
  lists) and stay untouched, so appended IDs take their existing
  out-of-range path there.

The dump and every derived file are local diagnostics. Never distribute them.
"""
import argparse
import hashlib
import json
import re
import struct
import subprocess
import tempfile
from pathlib import Path

from plan_dusk_battle_records import SOPHIE_FORMATION_TABLE, sophie_formations
from extract_fallen_ruins_gameplay import Executable

IMAGE_BASE = 0x140000000
TEXT_RVA = 0x1000
TABLES = {
    "formation": (SOPHIE_FORMATION_TABLE, 0x5C, "encounter"),
    "formation_names": (0xD9A0A0, 8, "encounter"),
    "monster_jp": (0xE59D00, 0x38, "monster"),
    "monster_en": (0xE5C950, 0x38, "monster"),
    "monster_sc": (0xE5F5A0, 0x38, "monster"),
    "monster_tc": (0xE621F0, 0x38, "monster"),
    "monster_names": (0xE64E40, 8, "monster"),
    "skill_jp": (0xE7FE40, 0x70, "skill"),
    "skill_en": (0xE94A80, 0x70, "skill"),
    "skill_sc": (0xEA96C0, 0x70, "skill"),
    "skill_tc": (0xEBE300, 0x70, "skill"),
    # Per-monster battle voice lists, indexed by monster ID with no bounds
    # check (0x140410f10). Appended monsters get an empty list.
    "monster_voices": (0xED92F0, 8, "monster"),
}
VANILLA_COUNTS = {"encounter": 451, "monster": 177, "skill": 725}
# Branches and setcc forms that follow a bounds compare.
INDEX_FORMS = {"ja", "jbe", "setbe", "seta"}      # compare against count - 1
COUNT_FORMS = {"jl", "jge", "jb", "jae", "setl", "setb"}  # compare against count
INSTRUCTION = re.compile(r"^\s*([0-9a-f]+):\s+(.*)$")


def splice(exe_path, text_path, output):
    data = bytearray(exe_path.read_bytes())
    text = text_path.read_bytes()
    pe, = struct.unpack_from("<I", data, 0x3C)
    optional, = struct.unpack_from("<H", data, pe + 20)
    name, virtual_size, virtual_address, raw_size, raw_offset = struct.unpack_from("<8sIIII", data, pe + 24 + optional)
    if not name.startswith(b".text") or virtual_address != TEXT_RVA or len(text) != virtual_size or raw_size < virtual_size:
        raise ValueError("The dump does not match this executable's .text section")
    data[raw_offset:raw_offset + virtual_size] = text
    output.write_bytes(data)
    return text


def disassemble(path, objdump, text_size):
    result = subprocess.run(
        [objdump, "-d", "--no-show-raw-insn", "-M", "intel", str(path),
         f"--start-address={IMAGE_BASE + TEXT_RVA:#x}", f"--stop-address={IMAGE_BASE + TEXT_RVA + text_size:#x}"],
        check=True, capture_output=True, text=True,
    )
    rows = []
    for line in result.stdout.splitlines():
        match = INSTRUCTION.match(line)
        if match:
            rows.append((int(match.group(1), 16) - IMAGE_BASE, match.group(2).strip()))
    return rows


def function_bounds(rows, index):
    start = index
    while start > 0 and rows[start - 1][1] != "int3":
        start -= 1
    end = index
    while end + 1 < len(rows) and rows[end + 1][1] != "int3":
        end += 1
    return rows[start][0], rows[end][0]


def plan(text, rows, required):
    lengths = {rows[i][0]: rows[i + 1][0] - rows[i][0] for i in range(len(rows) - 1)}
    index_of = {rva: i for i, (rva, _) in enumerate(rows)}

    def raw(rva, length):
        return text[rva - TEXT_RVA:rva - TEXT_RVA + length]

    references = []
    for rva, text_line in rows:
        match = re.search(r"\[rip\+0x[0-9a-f]+\]\s+# 0x([0-9a-f]+)$", text_line)
        if not match or not text_line.startswith("lea "):
            continue
        target = int(match.group(1), 16) - IMAGE_BASE
        for table, (base, stride, family) in TABLES.items():
            size = VANILLA_COUNTS[family] * stride
            if target in (base, base + size):
                length = lengths[rva]
                code = raw(rva, length)
                displacement, = struct.unpack_from("<i", code, length - 4)
                if rva + length + displacement != target:
                    raise ValueError(f"Displacement at {rva:#x} does not decode to its target")
                references.append({"rva": rva, "length": length, "table": table, "family": family,
                                   "kind": "base" if target == base else "end", "expected_hex": code.hex()})
    families_by_function = {}
    for reference in references:
        bounds = function_bounds(rows, index_of[reference["rva"]])
        families_by_function.setdefault(bounds, set()).add(reference["family"])

    patched, kept = [], []
    compare = re.compile(r"^cmp\s+([a-z0-9]+),0x([0-9a-f]+)$")
    for i, (rva, text_line) in enumerate(rows):
        match = compare.match(text_line)
        if not match:
            continue
        value = int(match.group(2), 16)
        follow = rows[i + 1][1].split()[0]
        for family, count in VANILLA_COUNTS.items():
            if (value, follow in INDEX_FORMS) not in ((count - 1, True), (count, False)):
                continue
            if follow not in INDEX_FORMS | COUNT_FORMS:
                continue
            bounds = function_bounds(rows, i)
            tiny = follow.startswith("set") and rows[i + 2][1] == "ret"
            same = family in families_by_function.get(bounds, ())
            length = lengths[rva]
            code = raw(rva, length)
            immediate, = struct.unpack_from("<I", code, length - 4)
            if immediate != value:
                continue  # Not an imm32 encoding; nothing to patch safely.
            new_count = required[family]
            entry = {
                "rva": rva, "length": length, "family": family, "form": follow,
                "old": value, "new": new_count - 1 if follow in INDEX_FORMS else new_count,
                "expected_hex": code.hex(), "follow_hex": raw(rows[i + 1][0], lengths[rows[i + 1][0]]).hex(),
                "function": [bounds[0], bounds[1]], "reason": "same-family table" if same else "validity predicate",
            }
            (patched if same or tiny else kept).append(entry)
    return references, patched, kept


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path, help="Mods/SophieText.bin from DumpDecryptedText")
    parser.add_argument("linked", type=Path, help="link_dusk_imports.py output")
    parser.add_argument("--sophie", type=Path, required=True)
    parser.add_argument("--objdump", default="objdump")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    linked = json.loads(args.linked.read_text(encoding="utf-8"))
    required = linked["required_table_counts"]
    if linked["vanilla_counts"] != VANILLA_COUNTS:
        raise SystemExit("Linked plan does not use the supported vanilla table sizes")
    exe = args.sophie / "Atelier_Sophie_DX.exe"
    if sum(1 for _ in sophie_formations(Executable(exe))) != VANILLA_COUNTS["encounter"]:
        raise SystemExit("Unexpected Sophie formation count")
    with tempfile.TemporaryDirectory() as scratch:
        copy = Path(scratch) / "decrypted.exe"
        text = splice(exe, args.dump, copy)
        rows = disassemble(copy, args.objdump, len(text))
    references, patched, kept = plan(text, rows, required)
    tables = {}
    for name, (base, stride, family) in TABLES.items():
        tables[name] = {"original_rva": base, "stride": stride, "family": family,
                        "original_count": VANILLA_COUNTS[family], "required_count": required[family],
                        "prefix_bytes": VANILLA_COUNTS[family] * stride,
                        # One zeroed entry past the end keeps terminator reads valid.
                        "capacity_bytes": (required[family] + 1) * stride}
    report = {
        "status": "full-text relocation plan",
        "text_sha256": hashlib.sha256(args.dump.read_bytes()).hexdigest(),
        "tables": tables,
        "references": references,
        "limits": patched,
        "kept_limits": kept,
        "formation_rows": [entry["formation_words"] for entry in linked["imports"]],
    }
    with args.output.open("x", encoding="utf-8") as stream:
        json.dump(report, stream, indent=1)
        stream.write("\n")
    print(f"{len(references)} table references ({sum(r['kind'] == 'end' for r in references)} end pointers), "
          f"{len(patched)} bounds patched, {len(kept)} bounds kept.")


if __name__ == "__main__":
    main()
