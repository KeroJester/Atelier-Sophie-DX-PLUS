#!/usr/bin/env python3
"""Compare staged Flameu attack tracks against the local Escha & Logy DX files."""
import argparse
import json
from pathlib import Path

from build_logy_skills import parse_ebd, split_cmds
from stage_dusk_enemy import (
    EL_DIR,
    SO_DIR,
    FLAMEU_PROJECTILE_CHARACTERS,
    FLAMEU_VOICE_IDS,
    flameu_battle_profile,
    flameu_effect_bindings,
    flameu_sound_ids,
    flameu_unresolved_cue,
    discover_tracer_bindings,
    SOURCE_TRACER_COMMAND,
    tracer_binding,
)


def audit_attack(source_path, staged_path, report, shared_effects, sound_ids, tracers):
    source, source_tail = parse_ebd(source_path.read_bytes())
    target, target_tail = parse_ebd(staged_path.read_bytes())
    missing = {
        (cue["thread"], cue["command"]): (int(cue["opcode"], 16), cue["operands"])
        for cue in report["unresolved_cues"]
    }
    errors = []
    if source_tail != target_tail or len(source) != len(target) or len(source) != report["threads"]:
        errors.append("thread count or trailer differs")
    for index, (original, translated) in enumerate(zip(source, target)):
        if original[:3] != translated[:3]:
            errors.append(f"thread {index} metadata differs")
        expected = []
        for command, (opcode, *args) in enumerate(split_cmds(original[3])):
            if flameu_unresolved_cue(opcode, args, shared_effects, sound_ids, tracers) is not None:
                if missing.pop((index, command), None) != (opcode, args):
                    errors.append(f"thread {index} command {command} is missing from the cue inventory")
                continue
            if opcode == SOURCE_TRACER_COMMAND:
                binding = tracer_binding(args, tracers)
                opcode = binding["opcode"]
                args.extend(binding["trailing_operands"])
            elif opcode == 0x73000063:
                args[1] = sound_ids[args[1]]
            elif opcode == 0x72000004:
                args[1] = FLAMEU_PROJECTILE_CHARACTERS[args[1]]
            elif opcode == 0x7500001F:
                args[0] = FLAMEU_VOICE_IDS[args[0]]
            elif opcode == 0x73000005 and args[:2] == [10000, report["source_boss_motion"]]:
                args[1] = args[1] if args[1] == 3 else args[1] - 1
            expected.append([opcode, *args])
        actual = [list(command) for command in split_cmds(translated[3])]
        if actual != expected:
            errors.append(f"thread {index} command sequence or operands differ")
    if missing:
        errors.append("cue inventory has extra entries")
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=EL_DIR)
    parser.add_argument("--sophie", type=Path, default=SO_DIR)
    parser.add_argument("--stage", type=Path, default=SO_DIR / "Mods/PlayableLogy/FlameuStage")
    args = parser.parse_args()

    manifest = json.loads((args.stage / "manifest.json").read_text(encoding="utf-8"))
    reports = manifest["staged_attack_audits"]
    if not reports:
        parser.error("no staged attacks in the manifest")
    verified_effects = flameu_effect_bindings(args.source, args.sophie)
    verified_sounds = flameu_sound_ids(args.source, args.sophie)
    verified_tracers = discover_tracer_bindings(args.source, args.sophie)
    shared_effects = {int(key) for key in manifest["sophie_effect_bindings"]}
    sound_ids = {int(key): value for key, value in manifest["sophie_sound_ids"].items()}
    tracers = {int(key): value for key, value in manifest.get("sophie_tracer_bindings", {}).items()}
    unsupported = (
        [f"effect {key}" for key in sorted(shared_effects - verified_effects.keys())]
        + [f"sound {key}" for key, value in sound_ids.items() if verified_sounds.get(key) != value]
        + [f"tracer {key}" for key, value in tracers.items() if verified_tracers.get(key) != value]
    )
    if unsupported:
        print("Bindings lack current reference evidence: " + ", ".join(unsupported))
    failed = bool(unsupported)
    source_records = flameu_battle_profile(args.source)["skills"]
    bindings = manifest["staged_skill_bindings"]
    for name, report in reports.items():
        for skill_id in report["source_skill_ids"]:
            record = source_records[skill_id]
            expected = {
                "display_name": record["name"],
                "combat_record": list(record["numeric_words"]),
                "script": manifest[f"sophie_{name}"],
            }
            if bindings.get(str(skill_id)) != expected:
                print(f"{name}: source skill binding differs for skill {skill_id}")
                failed = True
    for name, report in reports.items():
        errors = audit_attack(
            args.source / "Event/skill" / report["source_script"],
            args.stage / manifest[f"sophie_{name}"], report, shared_effects, sound_ids, tracers,
        )
        for error in errors:
            print(f"{name}: {error}")
        unresolved = report["unresolved_cues"]
        missing_sound = sum(cue["opcode"] == "0x73000063" for cue in unresolved)
        missing_vfx = sum(cue["opcode"] in ("0x73000026", "0x73000062") for cue in unresolved)
        missing_other = len(unresolved) - missing_vfx - missing_sound
        if not errors:
            print(f"{name}: {report['threads']} tracks checked, "
                  f"{missing_vfx} unresolved VFX cues, {missing_sound} unresolved sound cues, "
                  f"{missing_other} unresolved actor or motion bindings")
        failed |= bool(errors or unresolved)
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
