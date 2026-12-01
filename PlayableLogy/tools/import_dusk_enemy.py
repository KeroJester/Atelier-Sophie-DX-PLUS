#!/usr/bin/env python3
"""Stage an Escha & Logy DX encounter and report the bindings required in Sophie."""
import argparse
import json
from collections import Counter
from pathlib import Path

from build_dusk_kit import build_kit
from build_logy_assets import read_pak_files
from build_logy_skills import build_ebd, parse_ebd, split_cmds
from dusk_motion_bindings import discover_motion_bindings
from inspect_dusk_encounter import inspect_encounter
from plan_dusk_battle_records import plan_additive_registration, plan_battle_records
from dusk_damage_model import REFERENCE_DEF
from plan_dusk_monster_records import plan_monster_records
from plan_dusk_skill_records import plan_skill_records
from stage_dusk_combat import find_native_skill_candidates, plan_native_skill_slots, stage_combat_records
from validate_dusk_import import validate_build
from stage_dusk_enemy import (
    EL_DIR,
    SO_DIR,
    FLAMEU_SOURCE_GROUP,
    bind_sophie_characters,
    character_rows,
    sophie_character_tables,
    decompress_elixir,
    discover_tracer_bindings,
    SOURCE_TRACER_COMMAND,
    tracer_binding,
    flameu_effect_bindings,
    flameu_sound_ids,
    shared_sound_evidence,
    shared_sound_ids,
    read_crae,
    render_dependencies,
    stage,
    stage_archive,
    stage_encounter_voices,
)


def stage_actor_archives(source, sophie, output, actors):
    """Convert each unique battle actor archive using the shared asset converter."""
    root = source / "Data/x64"
    converted = {}
    for actor in actors.values():
        model = actor.get("model")
        if not model:
            continue
        path = root / model
        if not path.is_file():
            actor["staging_error"] = f"Missing source archive {model}"
            continue
        actor["staged_archives"] = []
        for archive in sorted(path.parent.glob("*.elixir.gz")):
            relative = archive.relative_to(root)
            if relative not in converted:
                try:
                    data = archive.read_bytes()
                    entries = read_crae(decompress_elixir(data))
                    dependencies = render_dependencies(source, sophie, {relative: entries})
                    staged = stage_archive(data, entries, {})
                except (AssertionError, ValueError) as error:
                    converted[relative] = {"error": str(error)}
                else:
                    target = output / "assets" / relative
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.write_bytes(staged)
                    converted[relative] = {"path": target.relative_to(output).as_posix(),
                                           "render_dependencies": dependencies}
            actor["staged_archives"].append(converted[relative])


def stage_actor_bindings(sophie, output, actors, source_rows):
    """Allocate scratch character table entries from Sophie's unused monster slots."""
    tables = sophie_character_tables(sophie)
    characters = tables["Chara"].findall("Chara")
    used_tags = {row.get("BaseTag") for row in characters}
    reserve_ids = [
        index for index, row in enumerate(characters)
        if 148 <= index < 188
        and row.get("Name") == f"予備{index - 147}"
        and row.get("BaseTag") == "E3D_COMMON_ITEM_DUMMY_01"
    ]
    reserve_tags = [
        row.get("BaseTag") for row in tables["CharaBase"]
        if (row.get("BaseTag") or "").startswith("MOB")
        and row.get("BaseTag") not in used_tags
        and "DUMMY" in row.get("Model", "")
    ]
    reserves = iter(zip(reserve_ids, reserve_tags))
    assigned = {}
    bindings = []
    for source_id, actor in sorted(actors.items()):
        archives = actor.get("staged_archives")
        if not archives or any("error" in archive for archive in archives):
            continue
        slot = next(reserves, None)
        if slot is None:
            actor["binding_error"] = "No unused Sophie character slot"
            continue
        target_id, target_tag = slot
        name = actor["display_name"]
        bindings.append((target_id, actor["base_tag"], name, target_tag, name))
        assigned[source_id] = {"sophie_actor_id": target_id, "sophie_base_tag": target_tag}

    destination = output / "sophie_character_tables"
    destination.mkdir()
    for name, contents in bind_sophie_characters(sophie, tables, source_rows, bindings):
        (destination / f"{name}.xml").write_bytes(contents)
    return assigned


def stage_script_previews(output, scripts, actor_bindings, effect_bindings, sound_ids, voice_ids, motions, tracers):
    """Rebind verified commands, preserving unresolved commands for offline inspection."""
    destination = output / "sophie_script_previews"
    destination.mkdir()
    for script in scripts.values():
        if "error" in script:
            continue
        unmapped = set(script["actor_ids"]) - actor_bindings.keys()
        if unmapped:
            script["unbound_actor_ids"] = sorted(unmapped)
            continue
        source = output / script["source_copy"]
        threads, trailer = parse_ebd(source.read_bytes())
        translated = []
        unresolved = []
        resolved_effects = set()
        resolved_sounds = {}
        for index, (kind, name, label, words) in enumerate(threads):
            rewritten = []
            for command, (opcode, *args) in enumerate(split_cmds(words)):
                pending = None
                if opcode == 0x72000004:
                    args[1] = actor_bindings[args[1]]["sophie_actor_id"]
                elif opcode == 0x73000026:
                    if args[3] in effect_bindings:
                        resolved_effects.add(args[3])
                    else:
                        pending = ("effect", args[3])
                elif opcode == SOURCE_TRACER_COMMAND:
                    binding = tracer_binding(args, tracers)
                    if binding is None:
                        pending = ("tracer", args[4] if len(args) > 4 else None)
                    else:
                        opcode = binding["opcode"]
                        args.extend(binding["trailing_operands"])
                elif opcode == 0x73000063:
                    source_id = args[1]
                    if source_id in sound_ids:
                        args[1] = sound_ids[source_id]
                        resolved_sounds[source_id] = args[1]
                    else:
                        pending = ("sound", source_id)
                elif opcode == 0x7500001F:
                    if args[0] in voice_ids:
                        args[0] = voice_ids[args[0]]
                    else:
                        pending = ("voice", args[0])
                elif opcode == 0x73000005:
                    motion = motions.get(args[1])
                    if motion is None:
                        pending = ("motion", args[1])
                    else:
                        args[1] = motion["target_id"]
                if pending is not None:
                    category, source_id = pending
                    unresolved.append({
                        "kind": category, "source_id": source_id, "track": index,
                        "command": command, "opcode": f"{opcode:#010x}", "operands": args,
                    })
                rewritten.extend((opcode, *args))
            translated.append((kind, name, label, rewritten))
        target = destination / source.name
        target.write_bytes(build_ebd(translated, trailer))
        script["sophie_preview"] = target.relative_to(output).as_posix()
        script["resolved_effect_ids"] = sorted(resolved_effects)
        script["translated_sound_ids"] = resolved_sounds
        script["unresolved_bindings"] = unresolved


def source_effect_dependencies(source, scripts):
    """Associate unresolved spawn and tracer IDs with their source G1E entries."""
    usage = Counter(
        (binding["kind"], binding["source_id"])
        for script in scripts.values() for binding in script.get("unresolved_bindings", ())
        if binding["kind"] in ("effect", "tracer")
    )
    if not usage:
        return []
    path = source / "Data/x64/Effect/000_All.elixir.gz"
    archive = read_crae(decompress_elixir(path.read_bytes()))
    names = {}
    for name, data in archive:
        prefix = name.split("_", 1)[0]
        if name.endswith(".g1e") and prefix.isdecimal():
            names[int(prefix)] = {"file": name, "size": len(data)}
    return [
        {"kind": kind, "source_id": source_id, "cue_count": count,
         "source_g1e": names.get(source_id)}
        for (kind, source_id), count in sorted(usage.items(), key=lambda row: (-row[1], row[0][0], row[0][1] or -1))
    ]


def native_presentation_command_shapes(sophie, scripts):
    """Compare missing cue opcode arities against native enemy and common events."""
    requested = {
        int(cue["opcode"], 16)
        for row in scripts.values() for cue in row.get("unresolved_bindings", ())
        if cue["kind"] in ("effect", "tracer", "sound")
    }
    if not requested:
        return {}
    usage = {opcode: Counter() for opcode in requested}

    def select(name):
        path = name.replace(chr(92), "/").casefold()
        return path.startswith(("/event/skill/skill_monster_", "/event/skill/skill_common_")) and path.endswith(".ebd")

    for _, data in read_pak_files(sophie / "PACK01.PAK", select):
        threads, _ = parse_ebd(data)
        for *_, words in threads:
            for opcode, *args in split_cmds(words):
                if opcode in usage:
                    usage[opcode][len(args)] += 1
    return {f"{opcode:#010x}": dict(sorted(counts.items())) for opcode, counts in sorted(usage.items())}


def import_encounter(source, sophie, output, encounter_id, reference_def=REFERENCE_DEF):
    if any(parent.name.casefold() == "vfs" for parent in (output, *output.parents)):
        raise ValueError("Choose an output directory outside the active VFS")
    manifest = inspect_encounter(source, encounter_id, sophie)
    output.mkdir(parents=True, exist_ok=False)
    script_output = output / "source_scripts"
    script_output.mkdir()
    for script in manifest["scripts"].values():
        if "file" in script:
            original = source / script["file"]
            target = script_output / original.name
            target.write_bytes(original.read_bytes())
            script["source_copy"] = target.relative_to(output).as_posix()
    actors = {**manifest["primary_actors"], **manifest["script_actors"]}
    stage_actor_archives(source, sophie, output, actors)
    tags = {actor["base_tag"] for actor in actors.values() if actor.get("base_tag")}
    manifest["source_character_rows"] = character_rows(source, tags)
    manifest["scratch_actor_bindings"] = stage_actor_bindings(
        sophie, output, actors, manifest["source_character_rows"],
    )

    effects = flameu_effect_bindings(source, sophie)
    sound_evidence = shared_sound_evidence(source, sophie)
    sounds = (flameu_sound_ids(source, sophie) if encounter_id == FLAMEU_SOURCE_GROUP
              else shared_sound_ids(sound_evidence))
    manifest["shared_cue_evidence"] = {
        "effects": effects,
        "sounds": sounds,
        "sound_reference_scripts": sound_evidence,
        "sound_mapping_scope": "Flameu and shared" if encounter_id == FLAMEU_SOURCE_GROUP else "shared",
    }
    voice_sources = {voice_id for row in manifest["scripts"].values()
                     for voice_id in row.get("voice_ids", ())}
    voice_ids, voice_errors = stage_encounter_voices(source, sophie, output, voice_sources)
    manifest["voice_bindings"] = voice_ids
    manifest["voice_errors"] = voice_errors
    motions = discover_motion_bindings(source, sophie)
    manifest["shared_motion_bindings"] = motions
    tracers = discover_tracer_bindings(source, sophie)
    manifest["shared_tracer_bindings"] = tracers
    stage_script_previews(
        output, manifest["scripts"], manifest["scratch_actor_bindings"], effects, sounds, voice_ids, motions, tracers,
    )

    manifest["native_presentation_command_shapes"] = native_presentation_command_shapes(sophie, manifest["scripts"])
    manifest["source_effect_dependencies"] = source_effect_dependencies(source, manifest["scripts"])

    # Keep the existing Flameu conversion as a regression target while the
    # reusable encounter, skill, and effect binding support is developed.
    if encounter_id == FLAMEU_SOURCE_GROUP:
        profile_output = output / "sophie_stage"
        stage(source, sophie, profile_output,
              ["MOB24A", "PC37", "E3D_MOB24A_03_BEE"],
              ["SKILL_COMMON_MOB24"], "flameu", True)
        manifest["sophie_stage_manifest"] = "sophie_stage/manifest.json"
        profile = json.loads((profile_output / "manifest.json").read_text(encoding="utf-8"))
        manifest["unresolved_cue_dependencies"] = profile["unresolved_cue_dependencies"]
        manifest["runtime_probe_slots"] = {
            "formation": profile["sophie_test_formation"],
            "stats": profile["sophie_test_stats"],
            "scope": "existing Flameu probe only",
        }
    manifest["sophie_battle_record_plan"] = plan_battle_records(
        sophie, manifest["encounter"], manifest["monsters"],
    )
    probe = manifest.get("runtime_probe_slots")
    if probe is not None:
        formation = manifest["sophie_battle_record_plan"]["formation"]
        tail = tuple(probe["formation"]["formation_words"][14:])
        if not any(tail == option["words"] for option in formation["native_tail_options"]):
            raise ValueError("The verified probe tail is absent from the native formation candidates")
        formation["record_words"][14:] = tail
        formation["tail_evidence"] = "existing Flameu probe formation"
    manifest["sophie_combat_records"] = stage_combat_records(sophie, output, manifest)
    manifest["sophie_monster_records"] = plan_monster_records(source, sophie, manifest, reference_def)
    manifest["sophie_skill_records"], manifest["sophie_skill_translation"] = plan_skill_records(
        source, sophie, manifest,
    )
    manifest["additive_registration_plan"] = plan_additive_registration(sophie, manifest)
    manifest["native_skill_candidates"] = find_native_skill_candidates(sophie, manifest["skills"])
    manifest["native_skill_slot_capacity"] = plan_native_skill_slots(sophie, manifest["skills"])
    manifest["activation_blockers"] = {
        "additive_runtime_registration": True,
        "native_encounter": manifest["encounter"]["group_id"],
        "native_monsters": {
            monster_id: sorted({row["field"] for row in record["unresolved"]})
            for monster_id, record in manifest["sophie_monster_records"].items() if record["unresolved"]
        },
        "native_skills": {
            skill_id: sorted({row["field"] for row in record["unresolved"]})
            for skill_id, record in manifest["sophie_skill_records"].items() if record["unresolved"]
        },
        "native_ai": [{
            "monster_id": monster["monster_id"],
            "stat_record_rva": variant["stat_record_rva"],
        } for monster in manifest["monsters"].values()
          for variant in monster["variants"] if variant["action_rules"]],
        "script_errors": [name for name, row in manifest["scripts"].items() if "error" in row],
        "actor_errors": {
            actor_id: actor.get("error") or actor.get("staging_error") or archive_errors
            for actor_id, actor in actors.items()
            if (archive_errors := [archive["error"] for archive in actor.get("staged_archives", ())
                                   if "error" in archive]) or "error" in actor or "staging_error" in actor
        },
        "unresolved_script_bindings": {
            name: len(row["unresolved_bindings"])
            for name, row in manifest["scripts"].items() if row.get("unresolved_bindings")
        },
        "requires_live_validation": True,
    }
    manifest["status"] = "offline staging"
    manifest["kit"] = "kit.json"
    # Use the same normalized key types as downstream tools loading the manifest.
    manifest = json.loads(json.dumps(manifest, ensure_ascii=False))
    kit = build_kit(output, manifest)
    with (output / manifest["kit"]).open("x", encoding="utf-8") as report:
        json.dump(kit, report, indent=2, ensure_ascii=False)
        report.write("\n")
    errors, _ = validate_build(output, manifest, sophie)
    if errors:
        raise ValueError("Generated kit did not pass offline validation: " + "; ".join(errors))
    with (output / "manifest.json").open("x", encoding="utf-8") as report:
        json.dump(manifest, report, indent=2, ensure_ascii=False)
        report.write("\n")
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("encounter", type=int, help="Source encounter group ID")
    parser.add_argument("--source", type=Path, default=EL_DIR, help="Escha & Logy DX install")
    parser.add_argument("--sophie", type=Path, default=SO_DIR, help="Sophie DX install")
    parser.add_argument("--output", type=Path, required=True, help="New scratch directory")
    parser.add_argument("--reference-def", type=int, default=REFERENCE_DEF,
                        help="Party DEF at which imported damage matches E&L (default %(default)s, endgame)")
    args = parser.parse_args()
    if args.reference_def <= 0:
        parser.error("--reference-def must be positive")
    manifest = import_encounter(args.source, args.sophie, args.output.resolve(), args.encounter,
                                args.reference_def)
    print(f"Staged {manifest['encounter']['group_name']}: "
          f"{len(manifest['monsters'])} distinct enemies, {len(manifest['scripts'])} source scripts")
    pending = Counter(
        binding["kind"] for script in manifest["scripts"].values()
        for binding in script.get("unresolved_bindings", ())
    )
    if pending:
        summary = ", ".join(f"{count} {kind}" for kind, count in sorted(pending.items()))
        print(f"Unresolved script bindings ({summary}).")
    print(f"Offline kit assembled and validated at {args.output / manifest['kit']}.")
    print(f"Activation pending. See {args.output / 'manifest.json'}.")


if __name__ == "__main__":
    main()
