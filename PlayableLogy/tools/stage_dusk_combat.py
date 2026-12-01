"""Encode native-layout AI records and retain source combat bindings for relocation."""
import struct

from extract_fallen_ruins_gameplay import Executable

SOPHIE_MONSTER_TABLE = 0xE59D00
SOPHIE_MONSTER_COUNT = 177
AI_BANK_SIZE = 0x38
RULE_SIZE = 0x20
MOVE_BANK_SIZE = 14
TERMINATOR = (-1, 0, 0, 0, 0, 0, 0, 0)


def sophie_ai_signatures(exe):
    """Read rule families from both contexts of native Sophie monsters."""
    rule_pointers = set()
    for monster in range(SOPHIE_MONSTER_COUNT):
        record = exe.offset(SOPHIE_MONSTER_TABLE + 0x38 * monster)
        stats, = exe.unpack("<Q", record + 0x30)
        if not stats:
            continue
        bank, = exe.unpack("<Q", exe.offset(stats - exe.base) + 0x60)
        if bank:
            rule_pointers.update(exe.unpack("<2Q", exe.offset(bank - exe.base)))
    signatures = set()
    for pointer in rule_pointers - {0}:
        for index in range(64):
            row = exe.unpack("<8i", exe.offset(pointer - exe.base + index * RULE_SIZE))
            if row[0] == -1:
                break
            signatures.add(row[:3])
        else:
            raise ValueError(f"Unterminated native Sophie AI rules at {pointer:#x}")
    return signatures


def stage_ai_bank(destination, monster_id, phase, rules, slots, moves, signatures):
    if len(slots) != 10:
        raise ValueError("Expected ten source AI selectors")
    unresolved = []
    for index, row in enumerate(rules):
        selector = row[5]
        if not 0 <= selector < len(slots) or slots[selector] not in moves:
            unresolved.append({"rule": index, "reason": "unbound move selector", "words": row})
        elif row[:3] not in signatures:
            unresolved.append({"rule": index, "reason": "rule family absent from native reference banks",
                               "words": row})
        elif row[:3] != (2, 0, 0) or row[3] != 0 or row[6:] != (-1, 0):
            unresolved.append({"rule": index, "reason": "conditional or state-changing rule needs validation",
                               "words": row})
        elif not 0 <= row[4] <= 100:
            unresolved.append({"rule": index, "reason": "chance outside native range", "words": row})

    # Both native context pointers are left zero on disk. The relocation
    # records identify the tentative shared list and require loader support.
    data = struct.pack("<2Q10i", 0, 0, *slots)
    data += b"".join(struct.pack("<8i", *row) for row in (*rules, TERMINATOR))
    path = destination / f"monster_{monster_id}_variant_{phase}.ai.bin"
    path.write_bytes(data)
    return {
        "file": path.relative_to(destination.parent).as_posix(),
        "pointer_relocations": [
            {"pointer_byte_offset": offset, "rule_list_byte_offset": AI_BANK_SIZE}
            for offset in (0, 8)
        ],
        "unresolved_rules": unresolved,
        "all_rules_use_native_chance_form": bool(rules) and not unresolved,
        "requires_context_validation": True,
    }


def stage_combat_records(sophie, output, manifest):
    destination = output / "sophie_combat_records"
    destination.mkdir()
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    signatures = sophie_ai_signatures(exe)
    records = {}
    for monster_id, monster in manifest["monsters"].items():
        variants = []
        for phase, variant in enumerate(monster["variants"], start=1):
            move_records = {}
            for move in variant["skills"]:
                slot = move["slot"]
                if not 0 <= slot < MOVE_BANK_SIZE or slot in move_records:
                    raise ValueError(f"Invalid source move slot {slot} for monster {monster_id}")
                record = manifest["skills"][move["skill_id"]]
                move_records[slot] = {
                    "source_skill_id": move["skill_id"],
                    "display_name": record["name"],
                    "source_combat_words": record["numeric_words"],
                    "source_script": move["script"],
                    "sophie_skill_id": None,
                }
            variant_record = {
                "source_stat_record_rva": variant["stat_record_rva"],
                "move_slots": [move_records.get(slot) for slot in range(MOVE_BANK_SIZE)],
            }
            action = variant["action_rules"]
            if action is not None:
                variant_record["ai"] = stage_ai_bank(
                    destination, monster_id, phase, action["rules"], action["slot_map"],
                    move_records, signatures,
                )
            variants.append(variant_record)
        records[monster_id] = variants
    return records


def find_native_skill_candidates(sophie, skills):
    """Record same-name native skill layouts as evidence without assigning IDs."""
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    by_name = {}
    for skill_id in range(0x2D5):
        address = 0xE94A80 + skill_id * 0x70
        offset = exe.offset(address)
        name_ptr, = exe.unpack("<Q", offset)
        if not name_ptr:
            continue
        name = exe.string(name_ptr)
        by_name.setdefault(name, []).append({
            "sophie_skill_id": skill_id,
            "record_rva": f"{address:#x}",
            "numeric_words": exe.unpack("<20i", offset + 0x10),
        })
    return {
        source_id: {"display_name": row["name"], "native_same_name_candidates": by_name.get(row["name"], [])}
        for source_id, row in skills.items()
    }


def plan_native_skill_slots(sophie, skills):
    """Find blank localized records with no references in primary native move banks."""
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    tables = (0xE7FE40, 0xE94A80, 0xEA96C0, 0xEBE300)
    referenced = set()
    for monster in range(SOPHIE_MONSTER_COUNT):
        record = exe.offset(SOPHIE_MONSTER_TABLE + 0x38 * monster)
        stats, = exe.unpack("<Q", record + 0x30)
        if not stats:
            continue
        moves, = exe.unpack("<Q", exe.offset(stats - exe.base) + 0x68)
        if moves:
            referenced.update(exe.unpack("<14i", exe.offset(moves - exe.base)))

    candidates = []
    for skill_id in range(0x2D5):
        if skill_id in referenced:
            continue
        addresses = [table + skill_id * 0x70 for table in tables]
        offsets = [exe.offset(address) for address in addresses]
        rows = [exe.unpack("<2Q20i2Q", offset) for offset in offsets]
        if any(not row[0] or exe.data[exe.offset(row[0] - exe.base)] != 0 for row in rows):
            continue
        if any(row[2:22] != rows[0][2:22] for row in rows):
            continue
        candidates.append({
            "sophie_skill_id": skill_id,
            "localized_record_rvas": [f"{address:#x}" for address in addresses],
            "expected_records_hex": [exe.data[offset:offset + 0x70].hex() for offset in offsets],
        })
    return {
        "candidate_slots": candidates,
        "required_distinct_source_skills": len(skills),
        "candidate_shortfall": max(0, len(skills) - len(candidates)),
        "requires_reference_validation": True,
    }
