#!/usr/bin/env python3
"""Discover the source dependencies of an Escha & Logy DX encounter."""
import argparse
import json
from collections import defaultdict
from pathlib import Path
from xml.etree import ElementTree

from stage_dusk_enemy import EL_DIR, SO_DIR, parse_xml, read_pak_file, read_source_encounter
from build_logy_skills import parse_ebd, split_cmds


def inspect_encounter(source, encounter_id, sophie=None):
    manifest = read_source_encounter(source, encounter_id)
    available = {path.name.casefold(): path for path in (source / "Event/skill").glob("*.ebd")}
    scripts = {}
    for monster in manifest["monsters"].values():
        for variant in monster["variants"]:
            for move in variant["skills"]:
                reference = move["script"]
                if reference:
                    name = Path(reference).name.casefold()
                    entry = scripts.setdefault(name, {"uses": []})
                    entry["uses"].append({
                        "monster_id": monster["monster_id"],
                        "stat_record_rva": variant["stat_record_rva"],
                        "slot": move["slot"],
                        "skill_id": move["skill_id"],
                    })

    for name, entry in scripts.items():
        path = available.get(name)
        if path is None:
            entry["error"] = "Source script file is missing"
            continue
        entry["file"] = path.relative_to(source).as_posix()
        try:
            threads, _ = parse_ebd(path.read_bytes())
            commands = [command for *_, words in threads for command in split_cmds(words)]
        except (ValueError, IndexError) as error:
            entry["error"] = str(error)
            continue
        entry["tracks"] = len(threads)
        entry["camera_tracks"] = sum(
            any(opcode >> 24 == 0x74 for opcode, *_ in split_cmds(words))
            for *_, words in threads
        )
        for key, opcode, operand in (
            ("actor_ids", 0x72000004, 1),
            ("motion_ids", 0x73000005, 1),
            ("effect_ids", 0x73000026, 3),
            ("tracer_ids", 0x73000062, 4),
            ("sound_ids", 0x73000063, 1),
            ("voice_ids", 0x7500001F, 0),
        ):
            entry[key] = sorted({args[operand] for cmd, *args in commands if cmd == opcode})

    actors = parse_xml((source / "Saves_EN/chara/Chara.xml").read_bytes())
    bases = {
        row.get("BaseTag"): row
        for row in parse_xml((source / "Saves/chara/CharaBase.xml").read_bytes())
    }
    target_ids = defaultdict(list)
    if sophie is not None:
        target_rows = ElementTree.fromstring(
            read_pak_file(sophie / "PACK01.PAK", r"\Saves\chara\Chara.xml")
        )
        for index, row in enumerate(target_rows):
            target_ids[row.get("BaseTag")].append(index)

    primary_ids = {}
    for monster_id in manifest["monsters"]:
        # This source character table stores its monster rows directly after
        # the first 18 character rows. Use the row ID because some combat
        # display names differ from their character names.
        actor_id = monster_id + 18
        if actor_id >= len(actors) or not (actors[actor_id].get("BaseTag") or "").startswith("MOB"):
            manifest["monsters"][monster_id]["actor_error"] = "Missing source monster character row"
            continue
        primary_ids[monster_id] = actor_id
        manifest["monsters"][monster_id]["primary_actor_id"] = actor_id

    script_actor_ids = {actor for entry in scripts.values() for actor in entry.get("actor_ids", ())}
    actor_rows = {}
    for actor in sorted(script_actor_ids | set(primary_ids.values())):
        if actor >= len(actors):
            actor_rows[actor] = {"error": "Source character ID is out of range"}
            continue
        row = actors[actor]
        tag = row.get("BaseTag")
        base = bases.get(tag)
        entry = {"display_name": row.get("Name"), "base_tag": tag}
        if base is not None and base.get("Directory") and base.get("Model"):
            entry["model"] = f"{base.get('Directory')}/{base.get('Model')}.elixir.gz"
        if sophie is not None:
            entry["sophie_same_tag_candidates"] = target_ids[tag]
        actor_rows[actor] = entry
    manifest["primary_actors"] = {actor_id: actor_rows[actor_id] for actor_id in primary_ids.values()}
    manifest["script_actors"] = {actor_id: actor_rows[actor_id] for actor_id in sorted(script_actor_ids)}
    manifest["scripts"] = scripts
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("encounter", type=int, help="Source encounter group ID")
    parser.add_argument("--source", type=Path, default=EL_DIR, help="Escha & Logy DX install")
    parser.add_argument("--sophie", type=Path, default=SO_DIR, help="Sophie DX install for actor candidates")
    parser.add_argument("--output", type=Path, required=True, help="New JSON report path")
    args = parser.parse_args()
    manifest = inspect_encounter(args.source, args.encounter, args.sophie)
    with args.output.open("x", encoding="utf-8") as output:
        json.dump(manifest, output, indent=2, ensure_ascii=False)
        output.write("\n")
    errors = sum("error" in entry for entry in manifest["scripts"].values())
    print(f"{manifest['encounter']['group_name']}: {len(manifest['monsters'])} enemy types, "
          f"{len(manifest['skills'])} skills, {len(manifest['scripts'])} scripts, {errors} script errors")
    return int(errors > 0)


if __name__ == "__main__":
    raise SystemExit(main())
