#!/usr/bin/env python3
"""Rebase additive battle IDs for a set of offline encounter imports."""
import argparse
import json
import os
from pathlib import Path

from link_dusk_assets import link_assets
from plan_dusk_monster_records import pack_monster_image, verify_monster_image
from stage_dusk_enemy import EL_DIR, SO_DIR
from validate_dusk_import import check_additive_registration


def link_imports(builds, output):
    imports = []
    seen = set()
    bases = None
    cursor = None
    for build in builds:
        root = build.resolve()
        if root in seen:
            raise ValueError(f"Repeated import directory: {root}")
        seen.add(root)
        report = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
        errors = []
        check_additive_registration(report, errors)
        if errors:
            raise ValueError(f"{root}: " + "; ".join(errors))
        plan = report["additive_registration_plan"]
        if bases is None:
            bases = plan["vanilla_counts"]
            cursor = bases.copy()
        elif plan["vanilla_counts"] != bases:
            raise ValueError(f"{root}: incompatible vanilla table bounds")
        monsters = {old: cursor["monster"] + index for index, old in
                    enumerate(sorted(plan["source_monster_to_sophie_id"].values()))}
        skills = {old: cursor["skill"] + index for index, old in
                  enumerate(sorted(plan["source_skill_to_sophie_id"].values()))}
        words = plan["formation_words"].copy()
        words[0] = cursor["encounter"]
        for index in (5, 7, 9):
            if words[index] in monsters:
                words[index] = monsters[words[index]]
        combat = {}
        for old, variants in plan["combat_by_sophie_monster_id"].items():
            combat[monsters[int(old)]] = [
                {**variant, "skill_ids_by_move_slot": [
                    skills[value] if value != -1 else -1 for value in variant["skill_ids_by_move_slot"]
                ]}
                for variant in variants
            ]
        monster_records = {}
        for source, old in plan["source_monster_to_sophie_id"].items():
            record = report["sophie_monster_records"][source]
            linked_variants = combat[monsters[old]]
            if len(linked_variants) != len(record["variants"]):
                raise ValueError(f"{root}: monster {source} combat and stat variants differ")
            monster_records[monsters[old]] = {
                **record,
                "variants": [{**variant, "skill_ids_by_move_slot": linked["skill_ids_by_move_slot"],
                              "ai": linked["ai"]}
                             for variant, linked in zip(record["variants"], linked_variants)],
            }
        try:
            build_path = Path(os.path.relpath(root, output.resolve().parent))
        except ValueError:  # Windows cannot express a relative path across drive letters.
            build_path = root
        imports.append({
            "build": build_path.as_posix(),
            "source_encounter_id": report["encounter"]["group_id"],
            "encounter_id": cursor["encounter"],
            "formation_words": words,
            "source_monster_to_sophie_id": {
                source: monsters[old] for source, old in plan["source_monster_to_sophie_id"].items()
            },
            "source_skill_to_sophie_id": {
                source: skills[old] for source, old in plan["source_skill_to_sophie_id"].items()
            },
            "combat_by_sophie_monster_id": combat,
            "monster_records": monster_records,
        })
        cursor["encounter"] += 1
        cursor["monster"] += len(monsters)
        cursor["skill"] += len(skills)
    return {
        "status": "offline battle ID link",
        "vanilla_counts": bases,
        "required_table_counts": cursor,
        "imports": imports,
        "requires_runtime_table_extension": True,
        "requires_asset_namespace_linking": True,
    }


def build_monster_image(report, linked_path):
    """Pack every linked monster with its AI bank bytes for the loader."""
    from plan_dusk_monster_records import translate_phase_rows

    shared_actors = None
    if report.get("asset_manifest"):
        assets = json.loads((linked_path.resolve().parent / report["asset_manifest"]).read_text(encoding="utf-8"))
        shared_actors = {int(source): row["sophie_actor_id"] for source, row in assets["actor_ids"].items()}
    monsters = {}
    for entry in report["imports"]:
        root = (linked_path.resolve().parent / entry["build"]).resolve()
        manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
        ai_banks = {
            variant["ai"]["file"]: variant["ai"]["pointer_relocations"]
            for variants in manifest["sophie_combat_records"].values()
            for variant in variants if variant.get("ai")
        }
        for monster_id, record in entry["monster_records"].items():
            variants = []
            for variant in record["variants"]:
                bank = None
                if variant["ai"] is not None:
                    bank = {"data": (root / variant["ai"]).read_bytes(),
                            "pointer_relocations": ai_banks[variant["ai"]]}
                if shared_actors is not None and variant.get("phase_rows"):
                    # Linked imports share one actor namespace; rebase the conditions to it.
                    rows = translate_phase_rows(variant["phase_rows"], shared_actors)
                    variant = {**variant, "sophie_phase_rows": rows, "emit_phase_rows": rows is not None}
                variants.append({**variant, "ai_bank": bank})
            monsters[int(monster_id)] = {**record, "variants": variants}
    packed = pack_monster_image(monsters)
    return packed, verify_monster_image(packed, monsters)


def build_skill_image(report, linked_path):
    """Pack every linked skill record under its linked Sophie skill ID."""
    from plan_dusk_skill_records import pack_skill_image, verify_skill_image

    skills = {}
    for entry in report["imports"]:
        root = (linked_path.resolve().parent / entry["build"]).resolve()
        manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
        for source, sophie_id in entry["source_skill_to_sophie_id"].items():
            skills[int(sophie_id)] = manifest["sophie_skill_records"][str(source)]
    packed = pack_skill_image(skills)
    return packed, verify_skill_image(packed, skills)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("builds", type=Path, nargs="+")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--asset-output", type=Path, help="Build a shared offline presentation namespace")
    parser.add_argument("--monster-image", type=Path, help="Write appended monster records for the loader")
    parser.add_argument("--skill-image", type=Path, help="Write appended skill records for the loader")
    parser.add_argument("--source", type=Path, default=EL_DIR, help="Escha & Logy DX install")
    parser.add_argument("--sophie", type=Path, default=SO_DIR, help="Sophie DX install")
    args = parser.parse_args()
    try:
        report = link_imports(args.builds, args.output)
        if args.asset_output is not None:
            if args.output.exists():
                raise FileExistsError(args.output)
            presentation = link_assets(
                [path.resolve() for path in args.builds], args.source, args.sophie, args.asset_output.resolve(),
            )
            try:
                relative = Path(os.path.relpath(presentation, args.output.resolve().parent))
            except ValueError:
                relative = presentation
            report["asset_manifest"] = relative.as_posix()
            assets = json.loads(presentation.read_text(encoding="utf-8"))
            report["requires_asset_namespace_linking"] = bool(
                assets["unbound_actor_ids"] or assets["voice_errors"]
            )
        with args.output.open("x", encoding="utf-8") as stream:
            json.dump(report, stream, indent=2, ensure_ascii=False)
            stream.write("\n")
        if args.monster_image is not None:
            packed, summary = build_monster_image(report, args.output)
            with args.monster_image.open("xb") as stream:
                stream.write(packed)
            print("Monster image round trip passed: {monsters} monsters, {relocations} relocations, "
                  "{image_bytes} bytes.".format(**summary))
        if args.skill_image is not None:
            packed, summary = build_skill_image(report, args.output)
            with args.skill_image.open("xb") as stream:
                stream.write(packed)
            print("Skill image round trip passed: {skills} skills, {relocations} relocations, "
                  "{image_bytes} bytes.".format(**summary))
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f"{error}\n")
    print(f"Linked {len(report['imports'])} encounter plans for offline inspection.")


if __name__ == "__main__":
    main()
