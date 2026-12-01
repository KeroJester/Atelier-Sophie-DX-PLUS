#!/usr/bin/env python3
"""Check an offline enemy import and optionally require activation readiness."""
import argparse
import json
import struct
from collections import Counter
from pathlib import Path

from build_dusk_kit import build_kit
from build_logy_skills import parse_ebd, split_cmds
from extract_fallen_ruins_gameplay import Executable
from plan_dusk_battle_records import sophie_formations
from plan_dusk_skill_records import SOPHIE_SLOTS, SOPHIE_WORDS, SOURCE_SLOTS, SLOT_WORDS
from plan_dusk_monster_records import (
    DROP_SLOTS, EMPTY_DROP, SOPHIE_MONSTER_TABLES, VARIANT_WORDS, calibrated_words, translate_phase_rows,
)
from stage_dusk_combat import AI_BANK_SIZE, MOVE_BANK_SIZE, SOPHIE_MONSTER_COUNT, TERMINATOR


def check_scripts(root, report, errors):
    actors = report["scratch_actor_bindings"]
    sounds = report["shared_cue_evidence"]["sounds"]
    motions = report["shared_motion_bindings"]
    voices = report["voice_bindings"]
    tracers = report["shared_tracer_bindings"]
    pending = Counter()
    for name, row in report["scripts"].items():
        if "sophie_preview" not in row:
            errors.append(f"{name}: missing Sophie script preview")
            continue
        source, a = parse_ebd((root / row["source_copy"]).read_bytes())
        target, b = parse_ebd((root / row["sophie_preview"]).read_bytes())
        if a != b or len(source) != len(target):
            errors.append(f"{name}: track count or trailer changed")
            continue
        for index, (src, dst) in enumerate(zip(source, target)):
            expected = []
            for opcode, *args in split_cmds(src[3]):
                if opcode == 0x72000004:
                    args[1] = actors[str(args[1])]["sophie_actor_id"]
                elif opcode == 0x73000063:
                    args[1] = sounds.get(str(args[1]), args[1])
                elif opcode == 0x7500001F:
                    args[0] = voices.get(str(args[0]), args[0])
                elif opcode == 0x73000005 and str(args[1]) in motions:
                    args[1] = motions[str(args[1])]["target_id"]
                elif opcode == 0x73000062 and len(args) == 19 and str(args[4]) in tracers:
                    binding = tracers[str(args[4])]
                    opcode = binding["opcode"]
                    args.extend(binding["trailing_operands"])
                expected.extend((opcode, *args))
            if src[:3] != dst[:3] or expected != dst[3]:
                errors.append(f"{name}: track {index} differs outside mapped operands")
        pending.update(item["kind"] for item in row["unresolved_bindings"])
    return pending


def check_combat(root, report, errors):
    for monster_id, monster in report["monsters"].items():
        generated = report["sophie_combat_records"][monster_id]
        if len(generated) != len(monster["variants"]):
            errors.append(f"Monster {monster_id}: variant count differs")
            continue
        for phase, (src, dst) in enumerate(zip(monster["variants"], generated), start=1):
            label = f"Monster {monster_id}, variant {phase}"
            expected = [None] * MOVE_BANK_SIZE
            for move in src["skills"]:
                skill = report["skills"][str(move["skill_id"])]
                expected[move["slot"]] = (
                    move["skill_id"], skill["name"], skill["numeric_words"], move["script"],
                )
            actual = [
                (row["source_skill_id"], row["display_name"], row["source_combat_words"], row["source_script"])
                if row else None for row in dst["move_slots"]
            ]
            if actual != expected:
                errors.append(f"{label}: source combat fields or slots changed")
            action = src["action_rules"]
            if action is None:
                continue
            ai = dst.get("ai")
            if not ai:
                errors.append(f"{label}: missing AI bank")
                continue
            data = (root / ai["file"]).read_bytes()
            header = struct.pack("<2Q10i", 0, 0, *action["slot_map"])
            body = b"".join(struct.pack("<8i", *row) for row in (*action["rules"], TERMINATOR))
            relocations = [{"pointer_byte_offset": off, "rule_list_byte_offset": AI_BANK_SIZE}
                           for off in (0, 8)]
            if data != header + body or ai["pointer_relocations"] != relocations:
                errors.append(f"{label}: AI bank or relocations differ")


def check_monster_records(report, errors):
    records = report.get("sophie_monster_records")
    if records is None:
        errors.append("Missing native monster record plan")
        return
    if records.keys() != report["monsters"].keys():
        errors.append("Native monster records do not cover the source monsters")
        return
    empty_drops = [*(word for _ in range(DROP_SLOTS) for word in EMPTY_DROP), 0, 0, 0]
    for monster_id, monster in report["monsters"].items():
        record = records[monster_id]
        label = f"Monster {monster_id}"
        if record["header_words"] != monster["monster_fields"]:
            errors.append(f"{label}: native header differs from the source header")
        if set(record["display_names"]) != set(SOPHIE_MONSTER_TABLES):
            errors.append(f"{label}: display names do not cover every Sophie language")
        # No item mapping exists yet, so any non-empty drop row is a substitution.
        if record["drop_words"] != empty_drops:
            errors.append(f"{label}: drops were substituted before the item mapping was verified")
        if len(record["variants"]) != len(monster["variants"]):
            errors.append(f"{label}: native variant count differs")
            continue
        template = record["native_template"]["variant_words"]
        for index, (src, dst) in enumerate(zip(monster["variants"], record["variants"])):
            reference_def = dst["damage_calibration"]["reference_def"]
            expected, _, calibration = calibrated_words(template, src["stat_header_words"], reference_def)
            if (dst["words"] != expected or dst["damage_calibration"] != calibration
                    or len(dst["words"]) != VARIANT_WORDS
                    or dst["source_stat_record_rva"] != src["stat_record_rva"]):
                errors.append(f"{label}, variant {index + 1}: native stat words differ")
            actors = {int(source): row["sophie_actor_id"] for source, row in report["scratch_actor_bindings"].items()
                      if row.get("sophie_actor_id") is not None}
            expected_rows = translate_phase_rows(dst["phase_rows"], actors) if dst["phase_rows"] else None
            if dst["sophie_phase_rows"] != expected_rows or dst["emit_phase_rows"] != (expected_rows is not None):
                errors.append(f"{label}, variant {index + 1}: phase rows are not the recorded translation")


def check_skill_records(report, errors):
    records = report.get("sophie_skill_records")
    if records is None or records.keys() != report["skills"].keys():
        errors.append("Native skill records do not cover the source skills")
        return
    effects = report["sophie_skill_translation"]["effects"]
    for skill_id, record in records.items():
        label = f"Skill {skill_id}"
        src, words = record["source_words"], record["words"]
        if record["display_name"] != report["skills"][skill_id]["name"] or len(words) != SOPHIE_WORDS:
            errors.append(f"{label}: native record does not match its source skill")
            continue
        if words[:3] != src[:3]:
            errors.append(f"{label}: type, target, or wait changed")
        unresolved = {row["field"] for row in record["unresolved"]}
        for slot, (a, b) in enumerate(zip(SOURCE_SLOTS, SOPHIE_SLOTS)):
            source_slot, native_slot = src[a:a + SLOT_WORDS], words[b:b + SLOT_WORDS]
            bonus = sum(row.get("added_power", 0) for row in record.get("approximations", ())
                        if row["field"] == f"slot{slot}.power")
            if native_slot[2:] != [source_slot[2] + bonus, source_slot[3] + bonus, *source_slot[4:]]:
                errors.append(f"{label}: slot {slot} values changed without a translation")
            mapped = effects.get(str(source_slot[0]))
            if source_slot[0] == -1:
                expected = -1
            elif f"slot{slot}.effect" in unresolved:
                expected = -1
            else:
                expected = mapped["sophie_effect"] if mapped else None
            if native_slot[0] != expected:
                errors.append(f"{label}: slot {slot} effect is not backed by recorded evidence")
        # Two source skills may share a script but must keep separate records.
        if record["script"] is not None and not record["script"].startswith("skill/Dusk_"):
            errors.append(f"{label}: script path leaves the imported namespace")


def check_additive_registration(report, errors):
    plan = report["additive_registration_plan"]
    bases = plan["vanilla_counts"]
    if plan["encounter_id"] < bases["encounter"]:
        errors.append("Additive encounter ID overlaps the vanilla table")
    for kind, source_records in (("monster", report["monsters"]), ("skill", report["skills"])):
        mapping = plan[f"source_{kind}_to_sophie_id"]
        if mapping.keys() != source_records.keys():
            errors.append(f"Additive {kind} IDs do not cover the source records")
        elif sorted(mapping.values()) != list(range(bases[kind], bases[kind] + len(mapping))):
            errors.append(f"Additive {kind} IDs are not unique and above the vanilla table")
    monster_ids = plan["source_monster_to_sophie_id"]
    skill_ids = plan["source_skill_to_sophie_id"]
    source_formation = report["sophie_battle_record_plan"]["formation"]
    expected = source_formation["record_words"].copy()
    expected[0] = plan["encounter_id"]
    for field, source_id in source_formation["source_monster_ids_by_word"].items():
        expected[int(field)] = monster_ids[str(source_id)]
    if plan["formation_words"] != expected:
        errors.append("Additive formation does not preserve the source member mapping")
    for source_id, variants in report["sophie_combat_records"].items():
        native = plan["combat_by_sophie_monster_id"][str(monster_ids[source_id])]
        if len(native) != len(variants):
            errors.append(f"Monster {source_id}: additive variant count differs")
            continue
        for src, dst in zip(variants, native):
            expected_moves = [skill_ids[str(move["source_skill_id"])] if move else -1
                              for move in src["move_slots"]]
            if (dst["skill_ids_by_move_slot"] != expected_moves
                    or dst["source_stat_record_rva"] != src["source_stat_record_rva"]
                    or dst["ai"] != src.get("ai", {}).get("file")):
                errors.append(f"Monster {source_id}: additive combat or AI reference differs")


def check_runtime_slots(sophie, report, errors):
    slots = report.get("runtime_probe_slots")
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    expected_counts = {
        "encounter": sum(1 for _ in sophie_formations(exe)),
        "monster": SOPHIE_MONSTER_COUNT,
        "skill": 0x2D5,
    }
    if report["additive_registration_plan"]["vanilla_counts"] != expected_counts:
        errors.append("Additive registration bases do not match the supported Sophie tables")
    capacity = report.get("native_skill_slot_capacity", {})
    for candidate in capacity.get("candidate_slots", ()):
        for address, expected in zip(candidate["localized_record_rvas"], candidate["expected_records_hex"]):
            offset = exe.offset(int(address, 16))
            data = bytes.fromhex(expected)
            if len(data) != 0x70 or exe.data[offset:offset + 0x70] != data:
                errors.append(f"Native skill slot {candidate['sophie_skill_id']}: record differs at {address}")
    if slots is None:
        return
    for name, address_key, expected_key in (
        ("formation", "target_group_rva", "expected_target_words"),
        ("stats", "target_stat_rva", "expected_stat_words"),
    ):
        record = slots[name]
        expected = record[expected_key]
        actual = exe.unpack(f"<{len(expected)}i", exe.offset(int(record[address_key], 16)))
        if list(actual) != expected:
            errors.append(f"Runtime probe {name}: expected original Sophie record differs")


def validate_build(root, report, sophie=None):
    errors = []
    pending = check_scripts(root, report, errors)
    check_combat(root, report, errors)
    check_monster_records(report, errors)
    check_skill_records(report, errors)
    check_additive_registration(report, errors)
    if sophie is not None:
        check_runtime_slots(sophie, report, errors)
    if "kit" in report:
        written = json.loads((root / report["kit"]).read_text(encoding="utf-8"))
        if written != build_kit(root, report):
            errors.append("Kit formation, combat references, or file checksums differ")
    return errors, pending


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--sophie", type=Path, help="Verify expected probe slots against this Sophie install")
    parser.add_argument("--require-ready", action="store_true")
    args = parser.parse_args()
    try:
        report = json.loads((args.build / "manifest.json").read_text(encoding="utf-8"))
        errors, pending = validate_build(args.build, report, args.sophie)
    except (OSError, ValueError, KeyError, struct.error) as error:
        print(f"Invalid import: {error}")
        return 1
    for error in errors:
        print(error)
    if errors:
        return 1
    print(f"Offline validation passed for {len(report['scripts'])} scripts and all combat variants.")
    for kind, count in sorted(pending.items()):
        print(f"{kind}: {count} unresolved cues")
    blockers = [name for name, value in report["activation_blockers"].items()
                if value or (name == "native_encounter" and value is not None)]
    if blockers:
        print("Activation blockers: " + ", ".join(blockers))
    return 2 if args.require_ready and (pending or blockers) else 0


if __name__ == "__main__":
    raise SystemExit(main())
