"""Derive shared battle motion IDs from matched native event tracks."""
from collections import defaultdict

from build_logy_assets import read_pak_file
from build_logy_skills import parse_ebd, split_cmds


# Common events and enemy skills present in both supported Steam builds.
MOTION_REFERENCE_SCRIPTS = (
    "SKILL_COMMON_MOB03A_SKILL_TIME_FLOW.ebd",
    "SKILL_COMMON_MOB11_APPEAR_00.ebd",
    "SKILL_COMMON_MOB21_APPEAR_00.ebd",
    "SKILL_COMMON_MOB23_SKILL02_MAIN.ebd",
    "SKILL_COMMON_MOB24_APPEAR_00.ebd",
    "SKILL_COMMON_MOB24_DEAD_00.ebd",
    "SKILL_COMMON_SYSTEM_ANNIHILATED.ebd",
    "Skill_MONSTER_CARRYSLUG_00_0.ebd",
    "Skill_MONSTER_GUARDSLUG_00_3.ebd",
    "Skill_MONSTER_MANTA_00_1.ebd",
    "Skill_MONSTER_MANTA_00_7.ebd",
)


def motion_commands(words):
    return [args for opcode, *args in split_cmds(words) if opcode == 0x73000005]


def discover_motion_bindings(source, sophie):
    files = {p.name.casefold(): p for p in (source / "Event/skill").glob("*.ebd")}
    matches = defaultdict(lambda: defaultdict(set))
    for name in MOTION_REFERENCE_SCRIPTS:
        source_file = files.get(name.casefold())
        if source_file is None:
            continue
        try:
            native = read_pak_file(sophie / "PACK01.PAK", f"\\Event\\skill\\{name}")
        except FileNotFoundError:
            continue
        source_tracks, _ = parse_ebd(source_file.read_bytes())
        target_tracks, _ = parse_ebd(native)
        if len(source_tracks) != len(target_tracks):
            continue
        for source_track, target_track in zip(source_tracks, target_tracks):
            if source_track[:3] != target_track[:3]:
                continue
            source_commands = motion_commands(source_track[3])
            target_commands = motion_commands(target_track[3])
            if len(source_commands) != len(target_commands):
                continue
            for a, b in zip(source_commands, target_commands):
                # Match actor alias, motion division, and transition blend.
                if len(a) == len(b) == 4 and a[:1] == b[:1] and a[2:] == b[2:]:
                    matches[a[1]][b[1]].add(source_file.name)
    return {
        source_id: {"target_id": target_id, "reference_scripts": sorted(references)}
        for source_id, targets in sorted(matches.items()) if len(targets) == 1
        for target_id, references in targets.items()
    }
