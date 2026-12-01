#!/usr/bin/env python3
"""Encode the full-text relocation plan for the loader (BattleTableActivation.h).

Layout (little endian), version 1:
  Header  "DBTA", version, tables, references, limits, formations, monsters
  Table   original RVA, stride, original count, required count
  Ref     RVA, table index (u8), kind (u8: 0 base, 1 end), length (u8), pad,
          expected instruction bytes (16, zero padded)
  Limit   RVA, old immediate, new immediate, length (u8), follow length (u8),
          pad (2), expected bytes (16), following branch/setcc bytes (8)
  Row     formation words (23 x i32)
  Chara   monster ID, Chara.xml row used by BtlChara::Init
"""
import argparse
import json
import struct
from pathlib import Path

TABLE_ORDER = ("formation", "formation_names", "monster_jp", "monster_en", "monster_sc", "monster_tc",
               "monster_names", "skill_jp", "skill_en", "skill_sc", "skill_tc", "monster_voices")


def monster_chara_rows(linked, linked_path):
    """Each appended monster's primary actor row, in the namespace its scripts use."""
    shared = None
    if linked.get("asset_manifest"):
        assets = json.loads((linked_path.parent / linked["asset_manifest"]).read_text(encoding="utf-8"))
        shared = {int(source): row["sophie_actor_id"] for source, row in assets["actor_ids"].items()}
    rows = {}
    for entry in linked["imports"]:
        root = (linked_path.parent / entry["build"]).resolve()
        manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
        bindings = {int(source): row["sophie_actor_id"] for source, row in manifest["scratch_actor_bindings"].items()
                    if row.get("sophie_actor_id") is not None}
        for source, sophie_id in entry["source_monster_to_sophie_id"].items():
            actor = manifest["monsters"][str(source)]["primary_actor_id"]
            table = shared if shared is not None else bindings
            if actor not in table:
                raise ValueError(f"Monster {source}: primary actor {actor} has no Sophie row")
            rows[int(sophie_id)] = table[actor]
    return rows


def encode(plan, linked, linked_path):
    tables = [plan["tables"][name] for name in TABLE_ORDER]
    index = {name: i for i, name in enumerate(TABLE_ORDER)}
    charas = monster_chara_rows(linked, linked_path)
    output = bytearray(struct.pack("<4s6I", b"DBTA", 1, len(tables), len(plan["references"]),
                                   len(plan["limits"]), len(plan["formation_rows"]), len(charas)))
    for table in tables:
        output.extend(struct.pack("<4I", table["original_rva"], table["stride"],
                                  table["original_count"], table["required_count"]))
    for reference in plan["references"]:
        code = bytes.fromhex(reference["expected_hex"])
        if len(code) > 16 or reference["length"] != len(code):
            raise ValueError(f"Reference at {reference['rva']:#x} has an unsupported length")
        output.extend(struct.pack("<IBBBx16s", reference["rva"], index[reference["table"]],
                                  0 if reference["kind"] == "base" else 1, len(code), code))
    for limit in plan["limits"]:
        code, follow = bytes.fromhex(limit["expected_hex"]), bytes.fromhex(limit["follow_hex"])
        if len(code) > 16 or len(follow) > 8:
            raise ValueError(f"Limit at {limit['rva']:#x} has an unsupported length")
        output.extend(struct.pack("<3IBB2x16s8s", limit["rva"], limit["old"], limit["new"],
                                  len(code), len(follow), code, follow))
    for words in plan["formation_rows"]:
        output.extend(struct.pack("<23i", *words))
    for monster_id in sorted(charas):
        output.extend(struct.pack("<2I", monster_id, charas[monster_id]))
    return bytes(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", type=Path, help="plan_dusk_table_relocation.py output")
    parser.add_argument("linked", type=Path, help="link_dusk_imports.py output")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    plan = json.loads(args.plan.read_text(encoding="utf-8"))
    linked = json.loads(args.linked.read_text(encoding="utf-8"))
    with args.output.open("xb") as stream:
        stream.write(encode(plan, linked, args.linked.resolve()))


if __name__ == "__main__":
    main()
