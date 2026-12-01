"""Plan native Sophie encounter rows and stat prefixes from source formations."""
from collections import defaultdict

from extract_fallen_ruins_gameplay import Executable


SOPHIE_FORMATION_TABLE = 0x8D7560
SOPHIE_FORMATION_NAMES = 0xD9A0A0
SOPHIE_FORMATION_WORDS = 23
SOURCE_FORMATION_WORDS = 14
MEMBER_ID_FIELDS = (5, 7, 9)
MATCH_FIELDS = (1, 2, 3, 4, 6, 8, 10)
UNVERIFIED_REFERENCE_FIELDS = (11, 12, 13)


def sophie_formations(exe):
    """Read the contiguous table up to its null name pointer."""
    for group_id in range(1024):
        pointer, = exe.unpack("<Q", exe.offset(SOPHIE_FORMATION_NAMES + group_id * 8))
        if not pointer:
            return
        name = exe.string(pointer)
        address = SOPHIE_FORMATION_TABLE + group_id * SOPHIE_FORMATION_WORDS * 4
        words = exe.unpack(f"<{SOPHIE_FORMATION_WORDS}i", exe.offset(address))
        if not name.startswith("ENCOUNT_GROUP_") or words[0] != group_id:
            raise ValueError(f"Unexpected Sophie formation {group_id} at {address:#x}")
        yield group_id, name, words
    raise ValueError("Sophie formation table has no verified terminator")


def plan_formation(source, native_rows):
    groups_by_tail = defaultdict(list)
    source_words = source["formation_words"]
    for group_id, name, words in native_rows:
        if all(words[index] == source_words[index] for index in MATCH_FIELDS):
            groups_by_tail[words[SOURCE_FORMATION_WORDS:]].append({
                "group_id": group_id, "group_name": name,
            })

    words = list(source_words)
    words[0] = None
    members = {}
    unverified = {}
    for field in MEMBER_ID_FIELDS:
        if words[field] >= 0:
            members[field] = words[field]
            words[field] = None
    for field in UNVERIFIED_REFERENCE_FIELDS:
        if words[field] >= 0:
            unverified[field] = words[field]
            words[field] = None
    if len(groups_by_tail) == 1:
        words.extend(next(iter(groups_by_tail)))
    else:
        words.extend([None] * (SOPHIE_FORMATION_WORDS - SOURCE_FORMATION_WORDS))
    return {
        "record_words": words,
        "source_monster_ids_by_word": members,
        "unverified_source_references_by_word": unverified,
        "native_tail_options": [
            {"words": tail, "matching_sophie_encounters": matches}
            for tail, matches in sorted(groups_by_tail.items())
        ],
    }


def plan_battle_records(sophie, encounter, monsters):
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    return {
        "formation": plan_formation(encounter, sophie_formations(exe)),
        "monster_stat_variants": {
            monster_id: [{
                "source_stat_record_rva": row["stat_record_rva"],
                "level_hp_atk_def_spd": row["stat_header_words"][:5],
                "source_action_rules": row["action_rules"],
            } for row in monster["variants"]]
            for monster_id, monster in monsters.items()
        },
    }


def plan_additive_registration(sophie, manifest):
    """Assign scratch IDs above vanilla bounds without selecting replacement records."""
    from stage_dusk_combat import SOPHIE_MONSTER_COUNT

    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    encounter_base = sum(1 for _ in sophie_formations(exe))
    # The native skill accessor accepts IDs through 0x2d4 inclusive.
    bases = {"encounter": encounter_base, "monster": SOPHIE_MONSTER_COUNT, "skill": 0x2D5}
    monster_ids = {source_id: bases["monster"] + index
                   for index, source_id in enumerate(sorted(manifest["monsters"]))}
    skill_ids = {source_id: bases["skill"] + index
                 for index, source_id in enumerate(sorted(manifest["skills"]))}
    formation = manifest["sophie_battle_record_plan"]["formation"]
    words = formation["record_words"].copy()
    words[0] = bases["encounter"]
    for field, source_id in formation["source_monster_ids_by_word"].items():
        words[field] = monster_ids[source_id]
    combat = {
        monster_ids[source_id]: [
            {
                "source_stat_record_rva": row["source_stat_record_rva"],
                "skill_ids_by_move_slot": [
                    skill_ids[move["source_skill_id"]] if move is not None else -1
                    for move in row["move_slots"]
                ],
                "ai": row.get("ai", {}).get("file"),
            }
            for row in rows
        ]
        for source_id, rows in manifest["sophie_combat_records"].items()
    }
    return {
        "vanilla_counts": bases,
        "encounter_id": bases["encounter"],
        "source_monster_to_sophie_id": monster_ids,
        "source_skill_to_sophie_id": skill_ids,
        "formation_words": words,
        "combat_by_sophie_monster_id": combat,
        "requires_runtime_table_extension": True,
        "requires_rebase_when_combining_encounters": True,
    }
