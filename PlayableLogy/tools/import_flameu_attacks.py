#!/usr/bin/env python3
"""Import Flameu's supported attack scripts into a new scratch directory."""
import argparse
import json
from pathlib import Path

from stage_dusk_enemy import (
    EL_DIR,
    SO_DIR,
    FLAMEU_SOURCE_GROUP,
    FLAMEU_VOICE_IDS,
    flameu_battle_profile,
    stage_flameu_attacks,
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=EL_DIR, help="Escha & Logy DX install")
    parser.add_argument("--sophie", type=Path, default=SO_DIR, help="Sophie DX install")
    parser.add_argument("--output", type=Path, required=True, help="New scratch directory")
    args = parser.parse_args()
    battle = flameu_battle_profile(args.source)
    formation = next(group for group in battle["formations"] if group["group_id"] == FLAMEU_SOURCE_GROUP)
    scripts = {path.name.casefold(): path for path in (args.source / "Event/skill").glob("*.ebd")}
    manifest = {"status": "attack-only staging", "sophie_voice_ids": FLAMEU_VOICE_IDS}
    args.output.mkdir(parents=True, exist_ok=False)
    stage_flameu_attacks(args.source, args.sophie, args.output, formation, battle, scripts, manifest)
    (args.output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    dependencies = manifest["unresolved_cue_dependencies"]
    print(f"Imported {len(manifest['staged_attack_audits'])} of "
          f"{len(manifest['source_encounter_scripts'])} source scripts")
    print(f"{len(dependencies)} unresolved cue IDs across the source encounter")
    for row in dependencies[:10]:
        print(f"  {row['kind']} {row['source_id']}: {row['occurrences']} cues "
              f"across {len(row['scripts'])} source script(s)")


if __name__ == "__main__":
    main()
