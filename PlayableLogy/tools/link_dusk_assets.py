"""Share actor slots, voice banks, and assets among linked offline enemy kits."""
import hashlib
import json
from pathlib import Path
from shutil import copy2

from import_dusk_enemy import stage_actor_bindings, stage_script_previews
from stage_dusk_enemy import character_rows, stage_encounter_voices


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def link_assets(builds, source, sophie, output):
    """Rebuild one scratch presentation namespace from the linked kits."""
    if any(parent.name.casefold() == "vfs" for parent in (output, *output.parents)):
        raise ValueError("Choose an asset output directory outside the active VFS")
    reports = [json.loads((root / "manifest.json").read_text(encoding="utf-8")) for root in builds]
    actors = {}
    archives = {}
    voice_sources = set()
    for root, report in zip(builds, reports, strict=True):
        voice_sources.update(voice_id for row in report["scripts"].values()
                             for voice_id in row.get("voice_ids", ()))
        for key, actor in {**report["primary_actors"], **report["script_actors"]}.items():
            source_id = int(key)
            if source_id in actors and actors[source_id] != actor:
                raise ValueError(f"Conflicting definitions for source actor {source_id}")
            actors[source_id] = actor
            for asset in actor.get("staged_archives", ()):
                name = asset.get("path")
                if name is None:
                    continue
                file = root / name
                if (not file.resolve().is_relative_to(root.resolve())
                        or not name.startswith("assets/")):
                    raise ValueError(f"Asset path escapes the source kit: {name}")
                checksum = digest(file)
                archive_key = name.casefold()
                old = archives.setdefault(archive_key, (name, file, checksum))
                if old[0] != name or old[2] != checksum:
                    raise ValueError(f"Conflicting asset archive: {name}")

    output.mkdir(parents=True, exist_ok=False)
    for name, file, _ in archives.values():
        destination = output / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        copy2(file, destination)
    tags = {actor["base_tag"] for actor in actors.values() if actor.get("base_tag")}
    actor_ids = stage_actor_bindings(sophie, output, actors, character_rows(source, tags))
    voice_ids, voice_errors = stage_encounter_voices(source, sophie, output, voice_sources)
    kit_scripts = []
    for index, (root, report) in enumerate(zip(builds, reports, strict=True)):
        destination = output / "encounters" / str(index)
        (destination / "source_scripts").mkdir(parents=True)
        scripts = report["scripts"]
        for row in scripts.values():
            reference = row.get("source_copy")
            if reference:
                file = root / reference
                if not file.resolve().is_relative_to(root.resolve()):
                    raise ValueError(f"Script path escapes the source kit: {reference}")
                target = destination / "source_scripts" / file.name
                copy2(file, target)
                row["source_copy"] = target.relative_to(destination).as_posix()
        stage_script_previews(
            destination, scripts, actor_ids,
            {int(k): v for k, v in report["shared_cue_evidence"]["effects"].items()},
            {int(k): v for k, v in report["shared_cue_evidence"]["sounds"].items()},
            voice_ids,
            {int(k): v for k, v in report["shared_motion_bindings"].items()},
            {int(k): v for k, v in report["shared_tracer_bindings"].items()},
        )
        kit_scripts.append({
            "source_encounter_id": report["encounter"]["group_id"],
            "directory": destination.relative_to(output).as_posix(),
            "scripts": scripts,
        })
    report = {
        "status": "offline presentation link",
        "actor_ids": actor_ids,
        "unbound_actor_ids": sorted(actors.keys() - actor_ids.keys()),
        "voice_ids": voice_ids,
        "voice_errors": voice_errors,
        "archives": {name: checksum for name, _, checksum in archives.values()},
        "encounters": kit_scripts,
    }
    with (output / "presentation.json").open("x", encoding="utf-8") as stream:
        json.dump(report, stream, indent=2, ensure_ascii=False)
        stream.write("\n")
    return output / "presentation.json"
