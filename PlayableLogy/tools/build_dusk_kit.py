"""Assemble an offline enemy kit from the output of a single encounter import."""
import hashlib
from pathlib import Path


def build_kit(root, report):
    plan = report["additive_registration_plan"]
    kit_files = {}
    actors = {**report["primary_actors"], **report["script_actors"]}

    def include(path, role):
        relative = Path(path)
        file = root / relative
        if relative.is_absolute() or not file.resolve().is_relative_to(root.resolve()):
            raise ValueError(f"Kit file escapes the build: {path}")
        if path not in kit_files:
            with file.open("rb") as stream:
                digest = hashlib.file_digest(stream, "sha256").hexdigest()
            kit_files[path] = {"role": role, "size": file.stat().st_size, "sha256": digest}
        return path

    for actor in actors.values():
        for archive in actor.get("staged_archives", ()):
            if "path" in archive:
                include(archive["path"], "model_or_animation")
    for directory, role in (("sophie_character_tables", "character_table"), ("sophie_voice", "voice_bank")):
        for path in sorted((root / directory).rglob("*")):
            if path.is_file():
                include(path.relative_to(root).as_posix(), role)

    monsters = []
    for source_id, monster in report["monsters"].items():
        target_id = plan["source_monster_to_sophie_id"][source_id]
        actor_id = str(monster["primary_actor_id"]) if "primary_actor_id" in monster else None
        binding = report["scratch_actor_bindings"].get(actor_id)
        variants = []
        for src, dst in zip(monster["variants"], report["sophie_combat_records"][source_id], strict=True):
            moves = []
            for slot, move in enumerate(dst["move_slots"]):
                if move is None:
                    continue
                reference = move["source_script"]
                file = None
                if reference:
                    script = report["scripts"][Path(reference).name.casefold()]
                    preview = script.get("sophie_preview")
                    if preview:
                        file = include(preview, "script_preview")
                moves.append({
                    "slot": slot,
                    "source_skill_id": move["source_skill_id"],
                    "sophie_skill_id": plan["source_skill_to_sophie_id"][str(move["source_skill_id"])],
                    "display_name": move["display_name"],
                    "source_combat_words": move["source_combat_words"],
                    "script": file,
                })
            ai = dst.get("ai")
            variants.append({
                "base_stats": src["stat_header_words"][:5],
                "moves": moves,
                "ai_bank": include(ai["file"], "ai_bank") if ai else None,
                "ai_relocations": ai["pointer_relocations"] if ai else [],
            })
        monsters.append({
            "source_monster_id": int(source_id),
            "sophie_monster_id": target_id,
            "primary_actor_binding": binding,
            "display_name": monster["display_name"],
            "variants": variants,
        })
    return {
        "status": "offline kit",
        "source_encounter_id": report["encounter"]["group_id"],
        "sophie_encounter_id": plan["encounter_id"],
        "formation_words": plan["formation_words"],
        "monsters": monsters,
        "files": kit_files,
        "activation_blockers": report["activation_blockers"],
    }
