#!/usr/bin/env python3
"""Stage local Escha & Logy DX enemy assets for Sophie DX compatibility work.

The output is a scratch build. Character geometry, textures, and basic model
headers are converted. Materials, cloth, scripts, and registration still need
runtime validation or conversion.
"""
import argparse
import json
import re
from collections import defaultdict
import struct
from decimal import Decimal, ROUND_HALF_UP
from pathlib import Path
from xml.etree import ElementTree

from build_fallen_ruins import (
    EL_DIR,
    SO_DIR,
    convert_area_archives,
    convert_g1m_dx11_to_dx9,
    convert_g1t_dx11_to_dx9,
    decompress_elixir,
)
from build_logy_assets import compress_gust_gz, pack_crae, read_crae, read_pak_file, read_pak_files
from build_logy_skills import build_ebd, parse_ebd, split_cmds
from dusk_motion_bindings import discover_motion_bindings
from build_logy_swords import build_g1m, parse_g1m_chunks
from extract_fallen_ruins_gameplay import FIELD_INFO_EN, MAP_TABLE, Executable


# The same default RTXE record occurs in Sophie PC09A and native enemies.
SOPHIE_DEFAULT_RTXE = bytes.fromhex(
    "52545845 30313030 1c000000 01000000 01000400 0c000000 00000000"
)


def parse_xml(raw):
    encoding = "utf-8-sig" if raw.startswith(b"\xef\xbb\xbf") else "cp932"
    return ElementTree.fromstring(raw.decode(encoding))


def shader_registry(raw):
    return {row.get("String"): row.get("File") for row in parse_xml(raw).iter("Shader")
            if row.get("String") and row.get("File")}


def shader_bindings(chunk):
    """Yield the offset and name of each G1MG shader binding."""
    offset = 48
    while offset < len(chunk):
        section, size, _ = struct.unpack_from("<III", chunk, offset)
        if size < 12 or offset + size > len(chunk):
            raise ValueError("Invalid G1MG section size")
        if section == 0x10009:
            for index in range(offset + 12, offset + size - 27, 4):
                field = chunk[index:index + 16]
                # The fixed-size name precedes a group field and an FF sentinel.
                if chunk[index + 20:index + 24] != b"\xff" * 4:
                    continue
                if re.fullmatch(rb"[A-Za-z][A-Za-z0-9_-]*\x00*", field):
                    yield index, field.rstrip(b"\0").decode("ascii")
        offset += size


def model_shader_names(data):
    for kind, _, chunk in parse_g1m_chunks(data)[3]:
        if kind == b"GM1G":
            yield from (shader for _, shader in shader_bindings(chunk))


def flameu_cocoon_texture_pairs(model_entries):
    """Collect the original diffuse and grayscale texture indices per material."""
    pairs = set()
    for name, data in model_entries:
        if not name.endswith(".g1m"):
            continue
        for kind, _, geometry in parse_g1m_chunks(data)[3]:
            if kind != b"GM1G":
                continue
            blend_groups = [offset for offset, shader in shader_bindings(geometry)
                            if shader == "CharaMTSt2O"]
            if not blend_groups:
                continue
            sections = {}
            offset = 48
            while offset < len(geometry):
                section, size, count = struct.unpack_from("<3I", geometry, offset)
                sections[section] = (count, geometry[offset + 12:offset + size])
                offset += size
            material_count, material_data = sections[0x10002]
            materials = []
            offset = 0
            for _ in range(material_count):
                _, texture_count, repeated_count, _ = struct.unpack_from("<4I", material_data, offset)
                if texture_count != repeated_count:
                    raise ValueError(f"Unexpected texture bindings in {name}")
                offset += 16
                materials.append([struct.unpack_from("<H", material_data, offset + i * 12)[0]
                                  for i in range(texture_count)])
                offset += texture_count * 12
            mesh_count, meshes = sections[0x10008]
            if offset != len(material_data) or len(meshes) != mesh_count * 56:
                raise ValueError(f"Unexpected cocoon geometry layout in {name}")
            for group in blend_groups:
                count, = struct.unpack_from("<I", geometry, group + 24)
                for mesh in struct.unpack_from(f"<{count}I", geometry, group + 28):
                    material, = struct.unpack_from("<I", meshes, mesh * 56 + 24)
                    # DXBC reflection identifies sampler slots 0, 1, and 2
                    # as Diffuse, Specular, and Diffuse2 respectively.
                    diffuse, _, grayscale, *_ = materials[material]
                    pairs.add((diffuse, grayscale))
    if not pairs:
        raise ValueError("Missing Flameu cocoon texture pairs")
    return [{"diffuse": color, "grayscale": gray} for color, gray in sorted(pairs)]


PROBE_SHADERS = {
    "CharaFraBODY": "CharaMTDS",
    "CharaFraHAIR": "CharaMTDSO",
    "CharaFraSKIRT": "CharaMTDS",
    "CharaMTSt2O": "CharaMTSO",
    "CharaMTc2ATD": "CharaMTDS",
}


def stage_flameu_cocoon_shader(source, sophie):
    """Prepare the source shader in Sophie's existing reserved shader slot."""
    shader_name = "CharaMTSt2O"
    shader_path = Path("Shader") / f"{shader_name}.g1s"
    shader = (source / "Data/x64" / shader_path).read_bytes()
    if (shader[:8] != b"_S2G3000" or struct.unpack_from("<I", shader, 8)[0] != len(shader)
            or b"DXBC" not in shader or b"texture2Ratio\0" not in shader
            or b"sDiffuse2\0" not in shader):
        raise ValueError("Unexpected Flameu cocoon shader layout")

    registry_path = r"\Saves\shader\shader.xml"
    raw = read_pak_file(sophie / "PACK01.PAK", registry_path)
    registry = parse_xml(raw)
    reserve = registry.find(".//Shader[@Id='23']")
    if (reserve is None or reserve.get("String") != "CharaRESERVE0"
            or reserve.get("File") != "CharaMT.g1s"
            or registry.find(f".//Shader[@String='{shader_name}']") is not None):
        raise ValueError("Sophie shader slot 23 is unavailable")
    reserve.set("String", shader_name)
    reserve.set("File", shader_path.name)
    return shader_path, shader, ElementTree.tostring(registry, encoding="utf-8", xml_declaration=True)


def render_dependencies(source, sophie, archives):
    source_registry = shader_registry((source / "Saves/shader/shader.xml").read_bytes())
    target_registry = shader_registry(
        read_pak_file(sophie / "PACK01.PAK", r"\Saves\shader\shader.xml")
    )
    models = []
    cloth = []
    for path, entries in archives.items():
        for name, data in entries:
            if name.endswith(".g1m"):
                for shader in sorted(set(model_shader_names(data))):
                    # SM is a built-in shadow pass, absent from both XML registries.
                    if shader == "SM":
                        continue
                    models.append({
                        "archive": path.as_posix(),
                        "model": name,
                        "shader": shader,
                        "source_file": source_registry.get(shader),
                        "sophie_file": target_registry.get(shader),
                    })
            if name.endswith(".g1h"):
                cloth.append({"archive": path.as_posix(), "file": name,
                              "signature": data[:8].decode("ascii")})
    return {"model_shaders": models, "cloth": cloth}


def stage_character_model(data, probe_shaders):
    converted = convert_g1m_dx11_to_dx9(data)
    _, _, flags, chunks = parse_g1m_chunks(converted)
    output = []
    for name, version, chunk in chunks:
        if name == b"FM1G":
            if version != b"0300" or len(chunk) != 308 or any(chunk[204:]):
                raise ValueError("Unsupported source character FM1G metadata")
            chunk = struct.pack("<4s4sI", name, b"3200", 204) + chunk[12:204]
        elif name == b"RTXE":
            if version != b"1100" or chunk[12:] != bytes(4):
                raise ValueError("Unsupported source character RTXE metadata")
            chunk = SOPHIE_DEFAULT_RTXE
        elif name == b"GM1G" and probe_shaders:
            geometry = bytearray(chunk)
            for offset, shader in shader_bindings(chunk):
                if shader in probe_shaders:
                    geometry[offset:offset + 16] = probe_shaders[shader].encode("ascii").ljust(16, b"\0")
            chunk = bytes(geometry)
        output.append(chunk)
    return build_g1m(b"6300", flags, output)


def character_rows(source, tags):
    rows = {}
    for filename in ("Chara", "CharaBase", "CharaDiv", "CharaEffect", "CharaPartsChange"):
        directory = "Saves_EN" if filename == "Chara" else "Saves"
        path = source / directory / "chara" / f"{filename}.xml"
        root = parse_xml(path.read_bytes())
        rows[filename] = [row.attrib for row in root if row.get("BaseTag") in tags]
    return rows


def stage_archive(original, entries, probe_shaders):
    converted = []
    for name, data in entries:
        if name.endswith(".g1m"):
            data = stage_character_model(data, probe_shaders)
        elif name.endswith(".g1t"):
            data = convert_g1t_dx11_to_dx9(data, add_ext10=True)
        converted.append((name, data))
    if converted == entries:
        return original
    return compress_gust_gz(pack_crae(converted))


def describe_skill(path):
    threads, tail = parse_ebd(path.read_bytes())
    arities = {}
    for _, _, _, words in threads:
        for opcode, *operands in split_cmds(words):
            arities.setdefault(opcode, set()).add(len(operands))
    return {
        "file": path.name,
        "threads": len(threads),
        "trailer_bytes": len(tail),
        "opcode_operand_counts": {f"{op:#010x}": sorted(arities[op]) for op in sorted(arities)},
    }


def read_enemy_action_rules(exe, stats_offset):
    # E&L's action-rule getter reads the pointer at stat +0x30.
    # The bank begins with a pointer to 0x20-byte rows, terminated by -1.
    bank, = exe.unpack("<Q", stats_offset + 0x30)
    if not bank:
        return None
    bank_offset = exe.offset(bank - exe.base)
    rules, = exe.unpack("<Q", bank_offset)
    action_slots = exe.unpack("<10i", bank_offset + 8)
    rows = []
    if not rules:
        return {"slot_map": action_slots, "rules": rows}
    for index in range(64):
        row = exe.unpack("<8i", exe.offset(rules - exe.base + index * 0x20))
        if row[0] == -1:
            return {"slot_map": action_slots, "rules": rows}
        rows.append(row)
    raise ValueError("Missing enemy action-rule terminator")


def read_enemy_skill_records(exe, groups):
    skill_ids = {move["skill_id"] for group in groups for variant in group["variants"]
                 for move in variant["skills"]}
    records = {}
    for skill_id in sorted(skill_ids):
        rva = 0xD51ED0 + skill_id * 0x60
        row = exe.offset(rva)
        name, internal_name = exe.unpack("<2Q", row)
        if not name or not internal_name:
            raise ValueError(f"Missing source skill names at {rva:#x}")
        records[skill_id] = {
            "name": exe.string(name),
            "internal_name": exe.string(internal_name),
            "record_rva": f"{rva:#x}",
            "numeric_words": exe.unpack("<16i", row + 0x10),
        }
    return records


def read_monster_variants(exe, stats_rva):
    variants = []
    # The source accessor walks 0x50-byte rows until it sees level -1.
    for index in range(16):
        rva = stats_rva + index * 0x50
        offset = exe.offset(rva)
        stats = exe.unpack("<12i", offset)
        if stats[0] == -1:
            return variants
        moves_ptr, = exe.unpack("<Q", offset + 0x38)
        moves_offset = exe.offset(moves_ptr - exe.base) if moves_ptr else None
        moves = []
        # The first 14-entry bank belongs to the primary monster.
        for slot in range(14 if moves_offset is not None else 0):
            skill_id, path_ptr = exe.unpack("<i4xQ", moves_offset + slot * 16)
            if skill_id == -1:
                continue
            path = exe.string(path_ptr) if path_ptr else None
            moves.append({"slot": slot, "skill_id": skill_id, "script": path})
        variants.append({"stat_record_rva": f"{rva:#x}", "stat_header_words": stats,
                         "skills": moves, "action_rules": read_enemy_action_rules(exe, offset)})
    raise ValueError(f"Missing variant terminator after {stats_rva:#x}")


def read_enemy_formation(exe, group_id):
    if group_id < 0:
        raise ValueError("Encounter ID must be nonnegative")
    group_rva = 0x754BC0 + group_id * 0x38
    formation = exe.unpack("<14i", exe.offset(group_rva))
    group_name = exe.string(exe.unpack("<Q", exe.offset(0xCF84C0 + group_id * 8))[0])
    members = list(zip(formation[5:11:2], formation[6:11:2]))
    if (formation[0] != group_id or not group_name.startswith("ENCOUNT_GROUP_")
            or any((monster_id == -1 and count != 0) or (monster_id != -1 and count <= 0)
                   for monster_id, count in members)):
        raise ValueError(f"Unexpected source encounter at {group_rva:#x}")
    return {
        "group_id": group_id,
        "group_name": group_name,
        "group_rva": f"{group_rva:#x}",
        "formation_words": formation,
        "members": [{"monster_id": monster_id, "count": count}
                    for monster_id, count in members if monster_id != -1],
    }


def read_source_enemy(exe, monster_id):
    monster_name = exe.string(exe.unpack("<Q", exe.offset(0xD31680 + monster_id * 8))[0])
    monster_rva = 0xD34810 + monster_id * 0x30
    label, *fields, drops, stats = exe.unpack("<Q6i2Q", exe.offset(monster_rva))
    if not monster_name.startswith("MONSTER_") or not label or not stats:
        raise ValueError(f"Unexpected source monster at {monster_rva:#x}")
    return {
        "monster_id": monster_id,
        "monster_name": monster_name,
        "display_name": exe.string(label),
        "monster_rva": f"{monster_rva:#x}",
        "monster_fields": fields,
        "drop_header_words": exe.unpack("<12i", exe.offset(drops - exe.base)) if drops else None,
        "variants": read_monster_variants(exe, stats - exe.base),
    }


def read_source_encounter(source, group_id):
    """Extract an encounter and its unique monsters from the Steam E&L DX EN executable."""
    exe = Executable(source / "Atelier_Escha_and_Logy_EN.exe")
    encounter = read_enemy_formation(exe, group_id)
    monsters = {
        monster_id: read_source_enemy(exe, monster_id)
        for monster_id in dict.fromkeys(member["monster_id"] for member in encounter["members"])
    }
    return {
        "encounter": encounter,
        "monsters": monsters,
        "skills": read_enemy_skill_records(exe, monsters.values()),
    }


def flameu_battle_profile(source):
    """Read and verify the five source Flameu formations."""
    exe = Executable(source / "Atelier_Escha_and_Logy_EN.exe")
    groups = []
    for index in range(5):
        group_id, monster_id = 116 + index, 64 + index
        group = read_enemy_formation(exe, group_id)
        monster = read_source_enemy(exe, monster_id)
        if (group["group_name"] != f"ENCOUNT_GROUP_BOSS_TRUEBOSS_{index:02}"
                or group["members"] != [{"monster_id": monster_id, "count": 1}]
                or monster["monster_name"] != f"MONSTER_BOSS_TRUEBOSS_{index:02}"
                or monster["display_name"] != "Flameu"):
            raise ValueError(f"Unexpected Flameu encounter {group_id}")
        groups.append({**group, **monster})
    return {"formations": groups, "skills": read_enemy_skill_records(exe, groups)}


def flameu_field_spawn(source):
    """Recover Flameu's authored field position from the Core story event."""
    event = Path("Event/event/MM12_ST3/EVENT_MM12_ST3_031.ebd")
    threads, _ = parse_ebd((source / event).read_bytes())
    commands = [cmd for _, _, _, words in threads for cmd in split_cmds(words)]
    field_id = 97
    source_chara_id = 17
    if [0x7100000C, field_id] not in commands:
        raise ValueError("Flameu spawn event does not select source field 97")
    adds = [cmd for cmd in commands if cmd[:2] == [0x71000004, source_chara_id]]
    if len(adds) != 1 or len(adds[0]) != 15:
        raise ValueError("Unexpected Flameu field actor addition in the source event")
    add = adds[0]
    # Event words are unsigned in the file, even when the operands are signed.
    coordinates = struct.unpack("<3i", struct.pack("<3I", *add[5:8]))
    target_add = [add[0], 191, *add[2:], 0x7F000000]
    return {"event": event.as_posix(), "source_field_id": field_id,
            "target_field": "AREA_13_05", "source_actor_id": source_chara_id,
            "target_actor_id": 191, "target_addition_words": target_add,
            "position": [value / 100 for value in coordinates],
            "yaw_degrees": struct.unpack("<i", struct.pack("<I", add[9]))[0],
            "source_addition_words": add}


FLAMEU_VOICE_IDS = {
    10875: 15500, 10827: 15501, 10843: 15502,
    10829: 15503, 10836: 15504, 10845: 15505, 10846: 15506,
    10828: 15507, 10842: 15508, 10853: 15509, 10860: 15510,
    10863: 15511, 10847: 15512, 10848: 15513,
    10837: 15514, 10850: 15515, 10851: 15516, 10852: 15517,
    10862: 15518, 10865: 15519, 10866: 15520,
}


VOICE_LANGUAGES = (("Voice", "Voice"), ("Voice_EN", "EnglishVoice"))
TARGET_VOICE_SERIES = 15000


def source_voice_clip(source, language, voice_id):
    series = voice_id // 1000 * 1000
    base = source / "Data/x64/Sound" / language / f"Series{series:04d}"
    index = base.with_suffix(".fpl").read_bytes()
    slot = 4 + (voice_id - series) * 8
    if slot + 8 > len(index):
        raise ValueError(f"Source voice ID {voice_id} is outside its index")
    size, offset = struct.unpack_from("<2I", index, slot)
    with base.with_suffix(".fp").open("rb") as audio:
        audio.seek(offset)
        clip = audio.read(size)
    if len(clip) != size or not clip.startswith(b"KOVS"):
        raise ValueError(f"Invalid source voice clip {voice_id}")
    return clip


def read_target_voice_banks(sophie):
    banks = {}
    for _, language in VOICE_LANGUAGES:
        name = f"Series{TARGET_VOICE_SERIES}"
        base = sophie / "Mods/PlayableLogy/VFS/Sound" / language / name
        if not base.with_suffix(".fpl").is_file() or not base.with_suffix(".fp").is_file():
            base = sophie / "Data/Win32/Sound" / language / name
        banks[language] = (
            bytearray(base.with_suffix(".fpl").read_bytes()),
            bytearray(base.with_suffix(".fp").read_bytes()),
        )
    return banks


def voice_slot_is_free(index, target_id):
    slot = 4 + (target_id - TARGET_VOICE_SERIES) * 8
    return (4 <= slot <= len(index) - 8
            and struct.unpack_from("<2I", index, slot) == struct.unpack_from("<2I", index, 4))


def append_voice_clip(index, clips, target_id, blob):
    if not voice_slot_is_free(index, target_id):
        raise ValueError(f"Sophie voice slot {target_id} is unavailable")
    slot = 4 + (target_id - TARGET_VOICE_SERIES) * 8
    struct.pack_into("<2I", index, slot, len(blob), len(clips))
    clips.extend(blob)


def write_voice_banks(output, banks):
    for language, (index, clips) in banks.items():
        target = output / "sophie_voice" / language
        target.mkdir(parents=True)
        (target / f"Series{TARGET_VOICE_SERIES}.fpl").write_bytes(index)
        (target / f"Series{TARGET_VOICE_SERIES}.fp").write_bytes(clips)


def stage_flameu_voice(source, sophie, output):
    banks = read_target_voice_banks(sophie)
    for source_language, language in VOICE_LANGUAGES:
        for source_id, target_id in FLAMEU_VOICE_IDS.items():
            append_voice_clip(
                *banks[language], target_id, source_voice_clip(source, source_language, source_id),
            )
    write_voice_banks(output, banks)


def stage_encounter_voices(source, sophie, output, source_ids):
    """Allocate slots free in both languages, outside Flameu's existing range."""
    if not source_ids:
        return {}, {}
    banks = read_target_voice_banks(sophie)
    slots = iter(
        target_id for target_id in range(max(FLAMEU_VOICE_IDS.values()) + 1, TARGET_VOICE_SERIES + 1000)
        if all(voice_slot_is_free(index, target_id) for index, _ in banks.values())
    )
    bindings = {}
    errors = {}
    for source_id in sorted(source_ids):
        try:
            clips = {
                target: source_voice_clip(source, original, source_id)
                for original, target in VOICE_LANGUAGES
            }
        except (OSError, ValueError) as error:
            errors[source_id] = str(error)
            continue
        target_id = next(slots, None)
        if target_id is None:
            errors[source_id] = "No free Sophie voice slot in both languages"
            continue
        for language, clip in clips.items():
            append_voice_clip(*banks[language], target_id, clip)
        bindings[source_id] = target_id
    if bindings:
        write_voice_banks(output, banks)
    return bindings, errors


def flameu_intro_texture_blend(threads):
    """Read the original cocoon material cues in script order."""
    set_ratio = 0x72000021
    move_ratio = 0x72000022
    schedule = list(split_cmds(threads[0][3]))
    blend = [(index, cmd) for index, cmd in enumerate(schedule)
             if cmd[0] in (set_ratio, move_ratio)]
    if len(blend) != 2 or blend[0][1] != [set_ratio, 100] or blend[1][1] != [move_ratio, 0, 200, 0]:
        raise ValueError("Unexpected Flameu intro texture blend cues")
    start_index, (_, initial) = blend[0]
    move_index, (_, target, duration, interpolation) = blend[1]
    first_track = schedule.index([0x77000001, 1])
    bloom_track = next((cmd for cmd in schedule[move_index + 1:] if cmd[0] == 0x77000001), None)
    if start_index >= first_track or bloom_track != [0x77000001, 11]:
        raise ValueError("Unexpected Flameu intro texture blend placement")
    return {
        "shader": "CharaMTSt2O",
        "parameter": "texture2Ratio",
        "initial_percent": initial,
        "target_percent": target,
        "duration_hundredths": duration,
        "interpolation": interpolation,
    }


def stage_flameu_intro(source, sophie):
    filename = "SKILL_COMMON_MOB24_APPEAR_00.ebd"
    source_threads, _ = parse_ebd((source / "Event/skill" / filename).read_bytes())
    native_path = f"\\Event\\skill\\{filename}"
    threads, tail = parse_ebd(read_pak_file(sophie / "PACK01.PAK", native_path))
    if len(threads) != 28 or len(source_threads) != len(threads):
        raise ValueError("Unexpected Flameu intro layout")
    source_blend = flameu_intro_texture_blend(source_threads)
    if flameu_intro_texture_blend(threads) != source_blend:
        raise ValueError("Sophie's Flameu intro texture blend diverges from the source")

    # Sophie's native MOB24 script carries the original tracks with its own
    # motion, particle, and sound bindings. Restore PC37 in the second
    # auxiliary slot, which the native script registers as a common dummy.
    actor_args = {
        0x70000003: (0,), 0x75000067: (1,),
        0x73000002: (0,), 0x73000003: (0,), 0x73000004: (2,),
        0x73000005: (0,), 0x73000006: (0,), 0x73000008: (0,),
        0x73000009: (0,), 0x73000012: (2,), 0x73000026: (0, 5),
        0x7300002F: (0,), 0x73000030: (0,), 0x73000040: (0,),
        0x73000044: (0,), 0x73000063: (0,),
        0x74000004: (1,), 0x74000006: (1,), 0x74000007: (1,),
        0x74000009: (1, 7),
    }
    translated = []
    for index, (kind, name, label, words) in enumerate(threads):
        source_words = source_threads[index][3]
        if any(op >> 24 == 0x74 for op, *_ in split_cmds(source_words)) and words != source_words:
            raise ValueError("Sophie's Flameu intro camera diverges from the source")
        output = []
        for opcode, *args in split_cmds(words):
            if index == 0 and opcode == 0x72000004 and args == [1, 593]:
                args[1] = 191  # PC37, the flying Flameu actor
            elif index == 0 and opcode == 0x7500001F:
                args[0] = FLAMEU_VOICE_IDS[args[0]]
                # The original hide command exempts actor 10000. This event
                # binds the boss at 10001, and its PC37 actor is now a model
                # rather than the invisible effect dummy in Sophie's script.
                # Show both after auxiliary registration and before motion.
                output.extend((0x73000047, 10001, 1,
                               0x73000047, 10005, 1))
            for operand in actor_args.get(opcode, ()):
                if args[operand] == 10000:
                    args[operand] = 10001  # Bound to the live MOB24A actor by the intro loader
            output.extend((opcode, *args))
        translated.append((kind, name, label, output))
    return build_ebd(translated, tail), source_blend


FLAMEU_PROJECTILE_CHARACTERS = {680: 593, 743: 612, 789: 189, 790: 190, 791: 188}
FLAMEU_SOURCE_GROUP = 120
FLAMEU_LIVE_PROBE_ATTACKS = {361: 14, 438: 15, 365: 15}
FLAMEU_PREVIEW_ATTACKS = {
    431: 19, 366: 15, 368: 16, 369: 17, 433: 18,
    437: 3, 367: 18, 370: 17, 371: 17,
}


def flameu_attack_catalog(formation, skill_records):
    """Share presentation scripts across phases while retaining distinct combat records."""
    scripts = {}
    for phase, variant in enumerate(formation["variants"], start=1):
        for move in variant["skills"]:
            path = move["script"]
            if not path:
                continue
            skill_id = move["skill_id"]
            scripts.setdefault(path, []).append({
                "phase": phase,
                "slot": move["slot"],
                "skill_id": skill_id,
                "name": skill_records[skill_id]["name"],
            })
    return scripts


FLAMEU_NATIVE_EVENTS = ("SKILL_COMMON_MOB24_APPEAR_00.ebd", "SKILL_COMMON_MOB24_DEAD_00.ebd")


def flameu_native_event_threads(source, sophie, name):
    original, _ = parse_ebd((source / "Event/skill" / name).read_bytes())
    native, _ = parse_ebd(read_pak_file(sophie / "PACK01.PAK", f"\\Event\\skill\\{name}"))
    if len(original) != len(native):
        raise ValueError(f"{name} tracks do not align")
    return zip(original, native)


def flameu_effect_bindings(source, sophie):
    """Find common effects with identical data or matching native event cues."""
    registry = parse_xml(read_pak_file(sophie / "PACK01.PAK", r"\Saves\effect\eff_pack_list.xml"))
    common = next(row for row in registry if row.get("path") == "Effect/000_COMMON.elixir.gz")
    registered = {int(row.get("number")) for row in common}
    source_pack = (source / "Data/x64/Effect/000_All.elixir.gz").read_bytes()
    target_pack = read_pak_file(
        sophie / "PACK00_01.PAK", r"\Data\Win32\Effect\000_COMMON.elixir.gz"
    )
    target_entries = dict(read_crae(decompress_elixir(target_pack)))
    source_entries = dict(read_crae(decompress_elixir(source_pack)))
    common_names = {
        int(name.split("_", 1)[0]): name
        for name in source_entries
        if name.endswith(".g1e")
        and name.split("_", 1)[0].isdecimal()
        and int(name.split("_", 1)[0]) in registered
        and name in target_entries
    }
    bindings = {
        effect_id: "identical_g1e"
        for effect_id, name in common_names.items()
        if target_entries[name] == source_entries[name]
    }

    for name, original, native in shared_native_tracks(source, sophie):
        for a, b in matching_cue_positions(original, native, 0x73000026):
            if len(a) == 25 and a == b and a[3] in common_names:
                bindings.setdefault(a[3], name)
    return bindings



def shared_native_tracks(source, sophie):
    """Yield aligned tracks of shared native enemy and common battle scripts."""
    files = {path.name.casefold(): path for path in (source / "Event/skill").glob("*.ebd")}

    def shared_event(path):
        normalized = path.replace(chr(92), "/").casefold()
        return (normalized.startswith(("/event/skill/skill_common_", "/event/skill/skill_monster_"))
                and Path(normalized).name in files)

    for path, data in read_pak_files(sophie / "PACK01.PAK", shared_event):
        name = Path(path.replace(chr(92), "/")).name
        source_file = files[name.casefold()]
        original, _ = parse_ebd(source_file.read_bytes())
        native, _ = parse_ebd(data)
        if len(original) != len(native):
            continue
        for source_track, native_track in zip(original, native):
            if source_track[:3] == native_track[:3]:
                yield source_file.name, source_track[3], native_track[3]


def matching_cue_positions(original, native, opcode):
    source_cues = [args for command, *args in split_cmds(original) if command == opcode]
    native_cues = [args for command, *args in split_cmds(native) if command == opcode]
    return zip(source_cues, native_cues) if len(source_cues) == len(native_cues) else ()


SOURCE_TRACER_COMMAND = 0x73000062
SOPHIE_TRACER_COMMAND = 0x7300002F


def discover_tracer_bindings(source, sophie):
    """Find native tracer commands preserving all 19 authored source operands."""
    evidence = defaultdict(lambda: defaultdict(set))
    for name, original, native in shared_native_tracks(source, sophie):
        source_cues = [args for op, *args in split_cmds(original) if op == SOURCE_TRACER_COMMAND]
        native_cues = [args for op, *args in split_cmds(native) if op == SOPHIE_TRACER_COMMAND]
        if len(source_cues) != len(native_cues):
            continue
        for a, b in zip(source_cues, native_cues):
            if len(a) == 19 and b[:19] == a and b[19:] in ([], [0, 0]):
                evidence[a[4]][len(b)].add(name)
    bindings = {}
    for effect_id, shapes in sorted(evidence.items()):
        arity = min(shapes)
        bindings[effect_id] = {
            "opcode": SOPHIE_TRACER_COMMAND,
            "trailing_operands": [0] * (arity - 19),
            "reference_scripts": sorted(shapes[arity]),
        }
    return bindings


def tracer_binding(args, bindings):
    return bindings.get(args[4]) if len(args) == 19 else None


def shared_sound_evidence(source, sophie):
    """Derive common-bank sound candidates from exact non-ID cue operands."""
    matches = defaultdict(lambda: defaultdict(set))
    for name, original, native in shared_native_tracks(source, sophie):
        for a, b in matching_cue_positions(original, native, 0x73000063):
            if len(a) == len(b) == 6 and a[:1] == b[:1] and a[2:] == b[2:]:
                matches[a[1]][b[1]].add(name)
    return {source_id: {target: sorted(names) for target, names in sorted(options.items())}
            for source_id, options in sorted(matches.items())}


def shared_sound_ids(evidence):
    """Accept a shared mapping only if independent scripts agree on one target."""
    return {
        source_id: target
        for source_id, options in evidence.items() if len(options) == 1
        for target, names in options.items() if len(names) >= 2
    }


def flameu_sound_ids(source, sophie):
    """Recover sound-bank mappings from Sophie's native Flameu events."""
    sound_ids = {}
    for name in FLAMEU_NATIVE_EVENTS:
        for original, translated in flameu_native_event_threads(source, sophie, name):
            source_cues = [args for op, *args in split_cmds(original[3]) if op == 0x73000063]
            target_cues = [args for op, *args in split_cmds(translated[3]) if op == 0x73000063]
            if len(source_cues) != len(target_cues):
                raise ValueError(f"{name} sound cue counts differ")
            for source_cue, target_cue in zip(source_cues, target_cues):
                if source_cue[:1] != target_cue[:1] or source_cue[2:] != target_cue[2:]:
                    raise ValueError(f"{name} sound cue operands differ")
                source_id, target_id = source_cue[1], target_cue[1]
                if sound_ids.setdefault(source_id, target_id) != target_id:
                    raise ValueError(f"Ambiguous mapping for Flameu sound {source_id}")
    for source_id, target_id in shared_sound_ids(shared_sound_evidence(source, sophie)).items():
        sound_ids.setdefault(source_id, target_id)
    return sound_ids


def stage_flameu_attack(path, source_motion, shared_effects, sound_ids, tracers):
    """Translate the source timeline in order and record every unresolved cue."""
    threads, tail = parse_ebd(path.read_bytes())
    translated = []
    missing_cues = []
    actors = []
    for index, (kind, name, label, words) in enumerate(threads):
        output_words = []
        for command_index, (opcode, *args) in enumerate(split_cmds(words)):
            if flameu_unresolved_cue(opcode, args, shared_effects, sound_ids, tracers) is not None:
                missing_cues.append({
                    "thread": index,
                    "command": command_index,
                    "opcode": f"{opcode:#010x}",
                    "operands": args,
                })
                continue
            if opcode == SOURCE_TRACER_COMMAND:
                binding = tracer_binding(args, tracers)
                opcode = binding["opcode"]
                args.extend(binding["trailing_operands"])
            if opcode == 0x73000063:
                args[1] = sound_ids[args[1]]
            if opcode == 0x72000004:
                source_actor = args[1]
                args[1] = FLAMEU_PROJECTILE_CHARACTERS[source_actor]
                actors.append({"slot": args[0], "source_character": source_actor,
                               "sophie_character": args[1]})
            if opcode == 0x7500001F:
                args[0] = FLAMEU_VOICE_IDS[args[0]]
            if opcode == 0x73000005:
                if args[0] == 10000 and args[1] == source_motion:
                    args[1] = source_motion if source_motion == 3 else source_motion - 1
                elif args[1] != 0:
                    raise ValueError(f"Unexpected motion in {path.name}: {args[:2]}")
            output_words.extend((opcode, *args))
        translated.append((kind, name, label, output_words))
    return build_ebd(translated, tail), {
        "source_script": path.name,
        "threads": len(threads),
        "source_boss_motion": source_motion,
        "actors": actors,
        "unresolved_cues": missing_cues,
    }


def flameu_unresolved_cue(opcode, args, effect_bindings, sound_ids, tracers):
    if opcode == 0x72000004 and args[1] not in FLAMEU_PROJECTILE_CHARACTERS:
        return "actor", args[1]
    if opcode == SOURCE_TRACER_COMMAND and tracer_binding(args, tracers) is None:
        return "tracer", args[4] if len(args) > 4 else None
    if opcode == 0x73000026 and args[3] not in effect_bindings:
        return "effect", args[3]
    if opcode == 0x73000063 and args[1] not in sound_ids:
        return "sound", args[1]
    return None


def flameu_cue_dependencies(catalog, available_skills, effect_bindings, sound_ids, tracers):
    """Group unresolved cues across unique source scripts, across the encounter."""
    groups = {}
    for reference, uses in catalog.items():
        path = available_skills[Path(reference).name.casefold()]
        threads, _ = parse_ebd(path.read_bytes())
        names = sorted({use["name"] for use in uses})
        for *_, words in threads:
            for opcode, *args in split_cmds(words):
                dependency = flameu_unresolved_cue(opcode, args, effect_bindings, sound_ids, tracers)
                if dependency is None:
                    continue
                kind, source_id = dependency
                row = groups.setdefault(dependency, {
                    "kind": kind, "source_id": source_id, "occurrences": 0, "scripts": {},
                })
                row["occurrences"] += 1
                script = row["scripts"].setdefault(path.name, {"names": names, "occurrences": 0})
                script["occurrences"] += 1
    return sorted(groups.values(), key=lambda row: (
        -row["occurrences"], row["kind"], -1 if row["source_id"] is None else row["source_id"],
    ))


def verify_flameu_beam_binding(source, sophie):
    """Check Eternal Winter's native Sophie beam counterpart before remapping it."""
    source_rows = parse_xml((source / "Saves_EN/chara/Chara.xml").read_bytes())
    target_rows = ElementTree.fromstring(
        read_pak_file(sophie / "PACK01.PAK", r"\Saves\chara\Chara.xml")
    )
    target_id = FLAMEU_PROJECTILE_CHARACTERS[743]
    expected = "E3D_XEF_MAGIC_BEAM"
    if source_rows[743].get("BaseTag") != expected or target_rows[target_id].get("BaseTag") != expected:
        raise ValueError("Unexpected Eternal Winter beam character binding")

    asset = "E3D_xEF_MAGIC_BEAM"
    source_pack = (source / "Data/x64/Obj" / asset / (asset + ".elixir.gz")).read_bytes()
    target_pack = read_pak_file(
        sophie / "PACK00_01.PAK", rf"\Data\Win32\Obj\{asset}\{asset}.elixir.gz"
    )
    original = dict(read_crae(decompress_elixir(source_pack)))
    native = dict(read_crae(decompress_elixir(target_pack)))
    attachment = asset + "Oid.bin"
    if attachment not in original or original[attachment] != native.get(attachment):
        raise ValueError("Eternal Winter beam object IDs differ")


def stage_flameu_attacks(source, sophie, output, source_formation, battle, available_skills, manifest):
    """Generate attack scripts and their audit data without staging other assets."""
    verify_flameu_beam_binding(source, sophie)
    motions = discover_motion_bindings(source, sophie)
    if motions.get(3, {}).get("target_id") != 3:
        raise ValueError("Unable to verify the guard motion binding for Workings of Life")
    manifest["source_encounter_scripts"] = flameu_attack_catalog(source_formation, battle["skills"])
    manifest["staged_attack_audits"] = {}
    manifest["staged_skill_bindings"] = {}
    manifest["source_encounter"] = source_formation
    passive_ids = {
        move["skill_id"]
        for variant in source_formation["variants"]
        for move in variant["skills"]
        if not move["script"]
    }
    manifest["source_passive_skills"] = {
        skill_id: battle["skills"][skill_id] for skill_id in sorted(passive_ids)
    }
    shared_effects = flameu_effect_bindings(source, sophie)
    manifest["sophie_effect_bindings"] = shared_effects
    sound_ids = flameu_sound_ids(source, sophie)
    manifest["sophie_sound_ids"] = sound_ids
    tracers = discover_tracer_bindings(source, sophie)
    manifest["sophie_tracer_bindings"] = tracers
    manifest["unresolved_cue_dependencies"] = flameu_cue_dependencies(
        manifest["source_encounter_scripts"], available_skills, shared_effects, sound_ids, tracers,
    )
    source_moves = {
        move["skill_id"]: move["script"]
        for variant in source_formation["variants"]
        for move in variant["skills"]
        if move["script"]
    }
    # The loader mounts only the live probe directory. Preview scripts
    # still need native skill records and runtime validation.
    skill_directory = Path("sophie_skill_scripts")
    (output / skill_directory).mkdir(exist_ok=True)
    preview_directory = Path("sophie_attack_previews")
    (output / preview_directory).mkdir()
    attacks = {**FLAMEU_LIVE_PROBE_ATTACKS, **FLAMEU_PREVIEW_ATTACKS}
    for slot, (skill_id, motion) in enumerate(attacks.items()):
        display_name = battle["skills"][skill_id]["name"]
        name = re.sub(r"[^a-z0-9]+", "_", display_name.lower().replace("'", "")).strip("_")
        source_reference = source_moves[skill_id]
        script_name = Path(source_reference).name.casefold()
        script, audit = stage_flameu_attack(available_skills[script_name], motion, shared_effects, sound_ids, tracers)
        live = skill_id in FLAMEU_LIVE_PROBE_ATTACKS
        path = (skill_directory / f"Skill_MONSTER_RESERVE_45_{slot}.ebd"
                if live else preview_directory / f"{name}.ebd")
        (output / path).write_bytes(script)
        manifest[f"sophie_{name}"] = path.as_posix()
        audit["source_skill_ids"] = sorted({
            use["skill_id"] for use in manifest["source_encounter_scripts"][source_reference]
        })
        for source_id in audit["source_skill_ids"]:
            record = battle["skills"][source_id]
            manifest["staged_skill_bindings"][source_id] = {
                "display_name": record["name"],
                "combat_record": record["numeric_words"],
                "script": path.as_posix(),
            }
        audit["mounted"] = live
        manifest["staged_attack_audits"][name] = audit


def stage_flameu_arena(source, field_id):
    # The Japanese executable has the same map records as the source field
    # extractor. The Core's normal battle preset points at BF_POINT25.
    exe = Executable(source / "Atelier_Escha_and_Logy.exe")
    map_name, = exe.unpack("<Q", exe.offset(MAP_TABLE + field_id * 0x20))
    preset, = exe.unpack("<i", exe.offset(FIELD_INFO_EN + field_id * 0x40) + 0x14)
    if exe.string(map_name) != "AREA_13_05" or preset != 25:
        raise ValueError("Unexpected source Core battle preset")
    arena = f"BF_POINT{preset:02}"
    # The original battle-field constructor reads this row and scales its
    # first three floats by 100 before applying the terrain transform.
    battle_exe = Executable(source / "Atelier_Escha_and_Logy_EN.exe")
    arena_record = battle_exe.offset(0xD6ECC0 + preset * 0xA0)
    name, *origin = battle_exe.unpack("<Q3f", arena_record)
    if battle_exe.string(name) != arena:
        raise ValueError("Unexpected source battle-field record")
    return arena, convert_area_archives(source, arena), origin


def sophie_formation_template(sophie):
    """Read Sophie's first native final-boss formation for layout comparison."""
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    group_id = 31
    group_rva = 0x8D7560 + group_id * 0x5C
    label_ptr, = exe.unpack("<Q", exe.offset(0xD9A0A0 + group_id * 8))
    name = exe.string(label_ptr)
    words = exe.unpack("<23i", exe.offset(group_rva))
    if name != "ENCOUNT_GROUP_LASTBOSS_A" or words[:7] != (31, 1, 4, 1, 1, 73, 1):
        raise ValueError("Unexpected Sophie final-boss formation template")
    return {"group_id": group_id, "group_name": name, "group_rva": f"{group_rva:#x}",
            "formation_words": words}


def sophie_flameu_skill_templates(sophie):
    """Inventory the localized native records behind the three current probe moves."""
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    tables = (0xE7FE40, 0xE94A80, 0xEA96C0, 0xEBE300)
    templates = {}
    for skill_id, expected_name in (
        (368, "Hand of the Almighty"),
        (369, "Word of All Creation"),
        (371, "Cauldron of the Beginning"),
    ):
        addresses = [base + skill_id * 0x70 for base in tables]
        offsets = [exe.offset(address) for address in addresses]
        english_name = exe.string(exe.unpack("<Q", offsets[1])[0])
        if english_name != expected_name:
            raise ValueError(f"Unexpected Sophie skill {skill_id}: {english_name}")
        records = [exe.unpack("<20i", offset + 0x10) for offset in offsets]
        if any(record != records[1] for record in records):
            raise ValueError(f"Sophie skill {skill_id} differs across language tables")
        templates[skill_id] = {
            "english_name": english_name,
            "record_rvas": [f"{address:#x}" for address in addresses],
            "record_size": 0x70,
            "numeric_words": records[1],
        }
    return templates


def stage_sophie_formation(sophie, source_formation, template):
    """Encode a smoke-test formation into Sophie's native encounter-row layout."""
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    group_id, monster_id = 41, 176
    group_name_ptr, = exe.unpack("<Q", exe.offset(0xD9A0A0 + group_id * 8))
    monster_name_ptr, = exe.unpack("<Q", exe.offset(0xE64E40 + monster_id * 8))
    group_rva = 0x8D7560 + group_id * 0x5C
    original = exe.unpack("<23i", exe.offset(group_rva))
    if (exe.string(group_name_ptr) != "ENCOUNT_GROUP_TEST_TEST5"
            or exe.string(monster_name_ptr) != "MONSTER_RESERVE_45"
            or original[:7] != (41, 1, 0, 1, 1, 69, 1)):
        raise ValueError("Unexpected Sophie test formation or reserve monster slot")

    source_words = source_formation["formation_words"]
    template_words = template["formation_words"]
    if source_words[1:5] != template_words[1:5] or source_words[6:] != template_words[6:14]:
        raise ValueError("Flameu formation fields differ from the Sophie single-boss template")
    words = list(source_words)
    words[0], words[5] = group_id, monster_id
    words.extend(template_words[14:])
    return {
        "source_group_id": source_formation["group_id"],
        "target_group_id": group_id,
        "target_group_rva": f"{group_rva:#x}",
        "target_monster_id": monster_id,
        "expected_target_words": original,
        "formation_words": words,
    }


def stage_sophie_test_stats(sophie, source_formation):
    """Map the shared level, HP, attack, defense, and speed fields."""
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    expected = (1, 20, 5, 6, 6)
    stat_rva = 0xE53160
    for table in (0xE59D00, 0xE5C950, 0xE5F5A0, 0xE621F0):
        for monster_id in range(177):
            pointer, = exe.unpack("<Q", exe.offset(table + monster_id * 0x38) + 0x30)
            if (pointer == exe.base + stat_rva) != (monster_id == 176):
                raise ValueError("Unexpected reference to Sophie's reserve monster stats")
    if exe.unpack("<5i", exe.offset(stat_rva)) != expected:
        raise ValueError("Unexpected stat fields for Sophie's reserve monster")
    source_stats = source_formation["variants"][0]
    return {"target_stat_rva": f"{stat_rva:#x}", "expected_stat_words": expected,
            "source_stat_record_rva": source_stats["stat_record_rva"],
            "stat_words": source_stats["stat_header_words"][:5]}


def sophie_character_tables(sophie):
    tables = {}
    for name in ("Chara", "CharaBase", "CharaDiv", "CharaEffect", "CharaPartsChange"):
        xml = read_pak_file(sophie / "PACK01.PAK", f"\\Saves\\chara\\{name}.xml")
        tables[name] = ElementTree.fromstring(xml)

    return tables


def flameu_character_tables(sophie, source_rows):
    """Bind Flameu and her supporting actors to verified Sophie reserve slots."""
    bindings = ((191, "PC37", "Flameu", "MOB04A"),
                (192, "MOB24A", "Flameu1", "MOB04B"),
                (FLAMEU_PROJECTILE_CHARACTERS[789], "E3D_MOB24A_01_SHIELD", None, "MOB04C"),
                (FLAMEU_PROJECTILE_CHARACTERS[790], "E3D_MOB24A_02_NEEDLE", None, "MOB04D"),
                (FLAMEU_PROJECTILE_CHARACTERS[791], "E3D_MOB24A_03_BEE", None, "MOB04E"))
    return bind_sophie_characters(sophie, sophie_character_tables(sophie), source_rows, [
        (*binding, "Flameu" if binding[2] else binding[1]) for binding in bindings
    ])


def bind_sophie_characters(sophie, tables, source_rows, bindings):
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    chara_rows = tables["Chara"].findall("Chara")
    base_rows = {row.get("BaseTag"): row for row in tables["CharaBase"]}
    for chara_id, source_tag, source_name, target_tag, display_name in bindings:
        pointer, = exe.unpack("<Q", exe.offset(0xE7E000 + chara_id * 8))
        chara_tag = exe.string(pointer)
        reserve_number = chara_id - 147
        target_chara = chara_rows[chara_id]
        target_base = base_rows.get(target_tag)
        if (chara_tag != f"CHARA_RESERVE_{reserve_number}"
                or target_chara.get("Name") != f"予備{reserve_number}"
                or target_chara.get("BaseTag") != "E3D_COMMON_ITEM_DUMMY_01"
                or target_base is None or "DUMMY" not in target_base.get("Model", "")
                or any(row.get("BaseTag") == target_tag for row in chara_rows)):
            raise ValueError(f"Unexpected Sophie character or base slot for {source_tag}")

        source_chara = next((row for row in source_rows["Chara"]
                             if row["BaseTag"] == source_tag and (source_name is None or row["Name"] == source_name)), None)
        source_base = next((row for row in source_rows["CharaBase"]
                            if row["BaseTag"] == source_tag), None)
        if source_chara is None or source_base is None:
            raise ValueError(f"Missing source character or base row for {source_tag}")
        # Preserve Sophie-only character attributes, including EncHeight.
        target_chara.attrib.update(source_chara, BaseTag=target_tag,
                                  Name=display_name)
        target_base.attrib.clear()
        target_base.attrib.update(source_base, BaseTag=target_tag)

        for table_name in ("CharaDiv", "CharaEffect", "CharaPartsChange"):
            table = tables[table_name]
            key = "CharaTag" if table_name == "CharaEffect" else "BaseTag"
            value = chara_tag if table_name == "CharaEffect" else target_tag
            for row in list(table):
                if row.get(key) == value:
                    table.remove(row)
            for row in source_rows[table_name]:
                if row["BaseTag"] != source_tag:
                    continue
                attrs = {name: val for name, val in row.items() if name != "BaseTag"}
                attrs[key] = value
                if table_name == "CharaDiv":
                    # E&L stores seconds while Sophie stores 30 Hz frame boundaries.
                    for name, div in attrs.items():
                        if name.startswith("Div"):
                            start, end, loop = div.split(",")
                            frames = ["-1" if time == "-1" else str(
                                (Decimal(time) * 30).to_integral_value(rounding=ROUND_HALF_UP)
                            ) for time in (start, end)]
                            attrs[name] = ",".join((*frames, loop))
                ElementTree.SubElement(table, table_name, attrs)

    for name, table in tables.items():
        ElementTree.indent(table, space="\t")
        yield name, ElementTree.tostring(table, encoding="utf-8", xml_declaration=True)


def stage(source, sophie, output, tags, skill_prefixes, battle_profile, probe_render,
          probe_cocoon_shader=False):
    if any(parent.name.casefold() == "vfs" for parent in (output, *output.parents)):
        raise ValueError("Choose a scratch output directory outside the active VFS")
    if battle_profile == "flameu":
        tags = list(dict.fromkeys([*tags, "E3D_MOB24A_01_SHIELD", "E3D_MOB24A_02_NEEDLE"]))
    rows = character_rows(source, tags)
    base_rows = {row["BaseTag"]: row for row in rows["CharaBase"]}
    archive_paths = set()
    data_dir = source / "Data" / "x64"
    for tag in tags:
        if tag not in base_rows:
            raise ValueError(f"No CharaBase entry for {tag}")
        row = base_rows[tag]
        model = Path(row["Directory"]) / (row["Model"] + ".elixir.gz")
        if not (data_dir / model).is_file():
            raise ValueError(f"Missing source model {model}")
        archive_paths.update(path.relative_to(data_dir)
                             for path in (data_dir / model.parent).glob("*.elixir.gz"))

    battle = flameu_battle_profile(source) if battle_profile == "flameu" else None
    field_spawn = flameu_field_spawn(source) if battle is not None else None
    template = sophie_formation_template(sophie) if battle is not None else None
    source_formation = next(
        (group for group in battle["formations"] if group["group_id"] == FLAMEU_SOURCE_GROUP),
        None,
    ) if battle else None
    if battle and (source_formation is None or len(source_formation["variants"]) != 4
                   or any(row["stat_header_words"][0] != 99 for row in source_formation["variants"])):
        raise ValueError("Missing level 99 Flameu formation")
    formation = stage_sophie_formation(sophie, source_formation, template) if battle else None
    stats = stage_sophie_test_stats(sophie, source_formation) if battle else None
    skill_directory = source / "Event" / "skill"
    available_skills = {path.name.casefold(): path for path in skill_directory.glob("*.ebd")}
    skills = set()
    if battle is not None:
        for group in battle["formations"]:
            for variant in group["variants"]:
                for move in variant["skills"]:
                    if script := move["script"]:
                        path = available_skills.get(Path(script).name.casefold())
                        if path is None:
                            raise ValueError(f"Missing source script {script}")
                        skills.add(path)
    for prefix in skill_prefixes:
        matches = {path for path in available_skills.values()
                   if path.stem.casefold().startswith(prefix.casefold() + "_")}
        if not matches:
            raise ValueError(f"No source skill scripts matched {prefix}")
        skills.update(matches)
    skill_inventory = [describe_skill(path) for path in sorted(skills)]
    source_archives = {path: (data_dir / path).read_bytes() for path in sorted(archive_paths)}
    entries = {path: read_crae(decompress_elixir(data)) for path, data in source_archives.items()}
    dependencies = render_dependencies(source, sophie, entries)
    cocoon_shader = None
    if probe_cocoon_shader:
        if battle is None or not probe_render:
            raise ValueError("The cocoon shader probe requires the Flameu battle profile and --probe-render")
        cocoon_shader = stage_flameu_cocoon_shader(source, sophie)
    probe_shaders = {}
    if probe_render:
        target_shaders = shader_registry(read_pak_file(
            sophie / "PACK01.PAK", r"\Saves\shader\shader.xml"
        ))
        for model in dependencies["model_shaders"]:
            if model["sophie_file"] or (cocoon_shader and model["shader"] == "CharaMTSt2O"):
                continue
            shader = model["shader"]
            substitute = PROBE_SHADERS.get(shader)
            if substitute not in target_shaders:
                raise ValueError(f"No native probe shader for {shader}")
            probe_shaders[shader] = substitute
    archives = {path: stage_archive(data, entries[path], probe_shaders)
                for path, data in source_archives.items()}
    chara_tables = dict(flameu_character_tables(sophie, rows)) if battle is not None else {}
    arena = stage_flameu_arena(source, field_spawn["source_field_id"]) if field_spawn else None
    output.mkdir(parents=True, exist_ok=False)
    if cocoon_shader:
        shader_path, shader, registry = cocoon_shader
        destination = output / "assets" / shader_path
        destination.parent.mkdir(parents=True)
        destination.write_bytes(shader)
        (output / "sophie_shader.xml").write_bytes(registry)
    for path, data in archives.items():
        destination = output / "assets" / path
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(data)
    if chara_tables:
        destination = output / "sophie_character_tables"
        destination.mkdir()
        for name, xml in chara_tables.items():
            (destination / f"{name}.xml").write_bytes(xml)
    manifest = {
        "status": "offline staging only",
        "archives": [path.as_posix() for path in archives],
        "source_skill_scripts": skill_inventory,
        "source_character_rows": rows,
        "render_dependencies": dependencies,
        "probe_shader_substitutions": probe_shaders,
    }
    if battle is not None:
        manifest["source_battle_profile"] = battle
        manifest["source_field_spawn"] = field_spawn
        skill_directory = Path("sophie_skill_scripts")
        (output / skill_directory).mkdir()
        intro = skill_directory / "SKILL_DXPLUS_FLAMEU_APPEAR.ebd"
        intro_script, texture_blend = stage_flameu_intro(source, sophie)
        (output / intro).write_bytes(intro_script)
        stage_flameu_voice(source, sophie, output)
        manifest["sophie_intro"] = intro.as_posix()
        manifest["source_intro_texture_blend"] = texture_blend
        texture_blend["texture_pairs"] = flameu_cocoon_texture_pairs(
            entries[Path("Character/MOB24A/MOB24A_MODEL.elixir.gz")]
        )
        manifest["sophie_voice_ids"] = FLAMEU_VOICE_IDS
        stage_flameu_attacks(source, sophie, output, source_formation, battle, available_skills, manifest)
        manifest["sophie_projectile_character_ids"] = FLAMEU_PROJECTILE_CHARACTERS
        arena_name, arena_archives, arena_origin = arena
        arena_path = Path("sophie_battle_arena") / arena_name
        (output / arena_path).mkdir(parents=True)
        for filename, data in arena_archives.items():
            (output / arena_path / filename).write_bytes(data)
        arena_settings = arena_path / f"{arena_name}.xml"
        root = ElementTree.Element("root")
        ElementTree.SubElement(root, "terrain", offset=", ".join(map(str, arena_origin)))
        ElementTree.indent(root)
        ElementTree.ElementTree(root).write(output / arena_settings, encoding="utf-8", xml_declaration=True)
        manifest["sophie_battle_arena"] = {
            "source_field_battle_preset": 25,
            "path": arena_path.as_posix(),
            "archives": list(arena_archives),
            "settings": arena_settings.as_posix(),
            "source_translation": arena_origin,
        }
        manifest["sophie_skill_templates"] = sophie_flameu_skill_templates(sophie)
        manifest["sophie_formation_template"] = template
        manifest["sophie_test_formation"] = formation
        manifest["sophie_test_stats"] = stats
        (output / "sophie_test_formation.bin").write_bytes(
            struct.pack("<23i", *formation["formation_words"])
        )
        (output / "sophie_test_stats.bin").write_bytes(struct.pack("<5i", *stats["stat_words"]))
        (output / "sophie_field_spawn.bin").write_bytes(
            struct.pack("<16I", *field_spawn["target_addition_words"])
        )
    (output / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"Staged {len(archives)} archives and identified {len(skills)} source skill scripts")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=EL_DIR, help="Escha & Logy DX install")
    parser.add_argument("--sophie", type=Path, default=SO_DIR, help="Sophie DX install for shader comparison")
    parser.add_argument("--output", type=Path, required=True, help="New scratch directory")
    parser.add_argument("--skill-prefix", action="append", default=[],
                        help="Source EBD filename prefix, repeatable")
    parser.add_argument("--battle-profile", choices=("flameu",),
                        help="Include source executable battle records for a known enemy")
    parser.add_argument("--probe-render", action="store_true",
                        help="Use native shaders for the Flameu battle-load experiment")
    parser.add_argument("--probe-cocoon-shader", action="store_true",
                        help="Stage the original cocoon shader for a renderer compatibility test")
    parser.add_argument("tags", nargs="+", help="Source CharaBase tags")
    args = parser.parse_args()
    try:
        stage(args.source.resolve(), args.sophie.resolve(), args.output.resolve(),
              args.tags, args.skill_prefix, args.battle_profile, args.probe_render,
              args.probe_cocoon_shader)
    except (OSError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
