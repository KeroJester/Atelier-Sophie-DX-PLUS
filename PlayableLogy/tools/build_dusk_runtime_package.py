#!/usr/bin/env python3
"""Lay out a DuskStage directory for the loader's additive test mode.

Layout (paths inside each PAK directory mirror the PAK's internal paths):
  BattleTablePlan.bin, BattleMonsterImage.bin, BattleSkillImage.bin
  PACK01/Event/skill/Dusk_<script>.ebd      runtime attack scripts
  PACK01/Event/skill/Skill_<monster>_<n>.ebd normal-attack presentations
  PACK01/Saves/chara/*.xml                  character tables with scratch rows
  PACK00_01/Data/Win32/{Character,Obj,...}  converted archives
  package.json                              files, hashes, overlays, audit

Runtime scripts start from the importer's previews and drop every command
whose cue has no verified Sophie binding (effect, tracer, sound, voice,
motion). A source ID left in place would select an unrelated Sophie asset.
Each removal is listed in package.json.

Sophie plays a monster's normal attack through name-derived presentation
scripts `skill/Skill_<monster>_<30..33>.ebd`, one per chain count (the
battle code maps family members to their *_00 base first; appended IDs keep
their own name). E&L keeps the normal attack in move slot 0: 148 of 153
monsters label that skill "... Attack" or "... Normal". Each appended
monster's presentations therefore use its move-slot-0 runtime script.

Before writing package.json the builder audits every script the battle code
can request and every actor those scripts register, through the staged
tables to archives in the package or the vanilla PAKs. Missing pieces fail
the build.

The importer does not yet substitute the five E&L shaders Sophie lacks.
`--probe-stage` overlays the probe's shader-substituted model archives;
package.json records every overlay as a probe asset in use.
"""
import argparse
import hashlib
import json
import re
import shutil
from pathlib import Path

from build_logy_assets import read_pak_files
from build_logy_skills import build_ebd, parse_ebd, split_cmds

CHARACTER_TABLES = ("Chara.xml", "CharaBase.xml", "CharaDiv.xml", "CharaEffect.xml", "CharaPartsChange.xml")
NORMAL_ATTACK_SLOTS = (30, 31, 32, 33)
NORMAL_ATTACK_LABEL = re.compile(r"(Attack|Normal)", re.IGNORECASE)
REGISTER_ACTOR = 0x72000004
# Auxiliary actors registered in slot n are addressed as 10004 + n.
AUX_ACTOR_BASE = 10004
VANILLA_ARCHIVE_PAKS = ("PACK00_00.PAK", "PACK00_01.PAK", "PACK00_02.PAK")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def runtime_script(preview, unresolved):
    """The preview without commands whose cues have no verified binding."""
    threads, tail = parse_ebd(preview.read_bytes())
    drop = {(row["track"], row["command"]) for row in unresolved}
    output, removed = [], []
    for track, (kind, label, extra, words) in enumerate(threads):
        kept = []
        for command, (opcode, *args) in enumerate(split_cmds(words)):
            if (track, command) in drop:
                removed.append({"track": track, "command": command, "opcode": f"{opcode:#010x}"})
                continue
            kept.extend((opcode, *args))
        output.append((kind, label, extra, kept))
    if len(removed) != len(drop):
        raise ValueError(f"{preview.name}: unresolved cue positions do not match the preview")
    return build_ebd(output, tail), removed


def xml_rows(path, element):
    text = path.read_text(encoding="utf-8", errors="replace")
    return [dict(re.findall(r'(\w+)="([^"]*)"', body)) for body in re.findall(rf"<{element} ([^>]*)/>", text)]


def vanilla_archives(sophie):
    names = set()

    def remember(name):
        names.add(name.replace("\\", "/").lower())
        return False

    for pak in VANILLA_ARCHIVE_PAKS:
        for _ in read_pak_files(sophie / pak, remember):
            pass
    return names


def audit(output, manifest, monsters, sophie):
    """Check every requested script and every registered actor down to its archives."""
    problems, actors = [], {}
    skill_dir = output / "PACK01" / "Event" / "skill"
    chara = xml_rows(output / "PACK01" / "Saves" / "chara" / "Chara.xml", "Chara")
    bases = {row["BaseTag"]: row for row in xml_rows(output / "PACK01" / "Saves" / "chara" / "CharaBase.xml",
                                                     "CharaBase")}
    archive_root = output / "PACK00_01" / "Data" / "Win32"
    vanilla = vanilla_archives(sophie) if sophie is not None else None

    def archive(directory, stem):
        relative = f"{directory}/{stem}.elixir.gz"
        if (archive_root / relative).is_file():
            return "package"
        if vanilla is not None and f"/data/win32/{relative}".lower() in vanilla:
            return "vanilla"
        return None

    requested = set()
    for record in manifest["sophie_skill_records"].values():
        if record["script"]:
            requested.add(record["script"].removeprefix("skill/"))
    for name in monsters:
        requested.update(f"Skill_{name}_{slot}.ebd" for slot in NORMAL_ATTACK_SLOTS)
    for name in sorted(requested):
        path = skill_dir / name
        if not path.is_file():
            problems.append(f"requested script {name} is missing")
            continue
        threads, _ = parse_ebd(path.read_bytes())
        registered = {}
        used = set()
        for _, _, _, words in threads:
            for opcode, *args in split_cmds(words):
                if opcode == REGISTER_ACTOR:
                    registered[AUX_ACTOR_BASE + args[0]] = args[1]
                for value in args:
                    if AUX_ACTOR_BASE <= value < AUX_ACTOR_BASE + 16:
                        used.add(value)
        for actor in sorted(used - registered.keys()):
            # Operands in this range are usually actor references; flag unregistered ones for review.
            problems.append(f"{name}: actor {actor} is referenced but never registered")
        for actor, row in sorted(registered.items()):
            entry = actors.setdefault(row, {"row": row, "scripts": []})
            entry["scripts"].append(name)
    for row, entry in sorted(actors.items()):
        if not 0 <= row < len(chara):
            problems.append(f"Chara.xml has no row {row}")
            continue
        tag = chara[row].get("BaseTag")
        base = bases.get(tag)
        entry.update({"name": chara[row].get("Name"), "base_tag": tag})
        if base is None:
            problems.append(f"row {row} ({tag}) has no CharaBase entry")
            continue
        directory = base.get("Directory", "")
        for field in ("Model", "Motion1"):
            value = base.get(field)
            if not value:
                continue
            stem = value if "/" in value else f"{base['Model'].split('/')[0]}/{value}"
            where = archive(directory, stem)
            entry[field.lower()] = {"archive": f"{directory}/{stem}", "source": where}
            if where is None:
                problems.append(f"row {row} ({tag}) {field} archive {directory}/{stem} is missing")
    return {"actors": list(actors.values()), "problems": problems}


def build(linked_path, plan, monsters_bin, skills_bin, output, probe_stage=None, sophie=None):
    linked = json.loads(linked_path.read_text(encoding="utf-8"))
    if len(linked["imports"]) != 1:
        raise ValueError("The test package supports one import until linked asset namespaces are mounted")
    entry = linked["imports"][0]
    root = (linked_path.parent / entry["build"]).resolve()
    manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
    output.mkdir(parents=True, exist_ok=False)
    for source, name in ((plan, "BattleTablePlan.bin"), (monsters_bin, "BattleMonsterImage.bin"),
                         (skills_bin, "BattleSkillImage.bin")):
        shutil.copyfile(source, output / name)

    scripts_by_source = {Path(row["source_copy"]).name: row for row in manifest["scripts"].values()
                         if "sophie_preview" in row}
    skill_dir = output / "PACK01" / "Event" / "skill"
    skill_dir.mkdir(parents=True)
    dropped = {}
    runtime = {}
    for record in manifest["sophie_skill_records"].values():
        if not record["script"] or record["script"] in runtime:
            continue
        name = record["script"].removeprefix("skill/")
        source_name = name.removeprefix("Dusk_")
        script = scripts_by_source[source_name]
        data, removed = runtime_script(root / script["sophie_preview"], script["unresolved_bindings"])
        (skill_dir / name).write_bytes(data)
        runtime[record["script"]] = data
        if removed:
            dropped[name] = [{**row, "kind": cue["kind"], "source_id": cue["source_id"]}
                             for row, cue in zip(removed, script["unresolved_bindings"])]

    normal_attacks = []
    internal_names = []
    for source_id, record in manifest["sophie_monster_records"].items():
        variant = manifest["monsters"][source_id]["variants"][0]
        slot0 = next((move for move in variant["skills"] if move["slot"] == 0), None)
        if slot0 is None:
            raise ValueError(f"Monster {source_id} has no move-slot-0 normal attack")
        skill = manifest["sophie_skill_records"][str(slot0["skill_id"])]
        label_ok = bool(NORMAL_ATTACK_LABEL.search(skill["label"]))
        internal_names.append(record["internal_name"])
        for slot in NORMAL_ATTACK_SLOTS:
            name = f"Skill_{record['internal_name']}_{slot}.ebd"
            (skill_dir / name).write_bytes(runtime[skill["script"]])
        normal_attacks.append({"monster": record["internal_name"], "slots": list(NORMAL_ATTACK_SLOTS),
                               "source_skill": slot0["skill_id"], "name": skill["display_name"],
                               "label": skill["label"], "script": skill["script"],
                               "label_says_normal_attack": label_ok})

    # The import's voice bank; its voice IDs are what the runtime scripts use.
    voice_bank = root / "sophie_voice"
    if manifest["voice_bindings"]:
        if not voice_bank.is_dir() or manifest["voice_errors"]:
            raise ValueError("Voice bindings exist but the voice bank is missing or reported errors")
        shutil.copytree(voice_bank, output / "sophie_voice")

    tables = output / "PACK01" / "Saves" / "chara"
    tables.mkdir(parents=True)
    for name in CHARACTER_TABLES:
        shutil.copyfile(root / "sophie_character_tables" / name, tables / name)

    archives = output / "PACK00_01" / "Data" / "Win32"
    shutil.copytree(root / "assets", archives)
    overlays = []
    if probe_stage is not None:
        probe_assets = probe_stage / "assets"
        for source in sorted(probe_assets.rglob("*")):
            if not source.is_file():
                continue
            relative = source.relative_to(probe_assets)
            target = archives / relative
            # Only replace archives the import already ships, plus shader files.
            if target.exists() or relative.parts[0] == "Shader":
                target.parent.mkdir(parents=True, exist_ok=True)
                replaced = digest(target) if target.exists() else None
                shutil.copyfile(source, target)
                overlays.append({"path": relative.as_posix(), "replaced_sha256": replaced,
                                 "probe_sha256": digest(target)})

    report = audit(output, manifest, internal_names, sophie)
    files = {path.relative_to(output).as_posix(): digest(path)
             for path in sorted(output.rglob("*")) if path.is_file()}
    package = {
        "status": "additive runtime test package",
        "encounter_id": entry["encounter_id"],
        "monsters": entry["source_monster_to_sophie_id"],
        "field_chara_row": next(iter(manifest["scratch_actor_bindings"].values()))["sophie_actor_id"],
        "normal_attack_presentations": normal_attacks,
        "dropped_unresolved_cues": dropped,
        "audit": report,
        "probe_overlays": overlays,
        "files": files,
    }
    (output / "package.json").write_text(json.dumps(package, indent=1) + "\n", encoding="utf-8")
    if report["problems"]:
        raise ValueError("Package audit failed: " + "; ".join(report["problems"]))
    return package


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("linked", type=Path)
    parser.add_argument("--plan", type=Path, required=True)
    parser.add_argument("--monsters", type=Path, required=True)
    parser.add_argument("--skills", type=Path, required=True)
    parser.add_argument("--probe-stage", type=Path, help="FlameuStage directory with shader-substituted models")
    parser.add_argument("--sophie", type=Path, help="Sophie install, to resolve archives Sophie already ships")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    package = build(args.linked.resolve(), args.plan, args.monsters, args.skills, args.output, args.probe_stage,
                    args.sophie)
    dropped = sum(len(rows) for rows in package["dropped_unresolved_cues"].values())
    print(f"DuskStage: encounter {package['encounter_id']}, {len(package['files'])} files, "
          f"{len(package['probe_overlays'])} probe overlays, {dropped} unresolved cues dropped, "
          f"{len(package['audit']['actors'])} registered actor rows audited.")


if __name__ == "__main__":
    main()
