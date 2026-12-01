"""Translate source skill records into native-layout Sophie skill records.

E&L skill row (0x60): name, internal label, 18 ints, description pointer.
Sophie skill row (0x70): name, internal label, 20 ints, description, script.
Both games use two 6-int effect slots (effect, attribute, min, max, a, b).
The headers differ. E&L has (type, target, wait, 0, tier, 0). Sophie has
(type, target, wait, h3, tier, h5, 0, 0).

Effect IDs index each game's ACT_* name table, and both effect switches
bound-check exactly those table sizes, so effects map by name. Attributes
map through E&L's item_effect.xml tags and Sophie's ATT_A_* enum. Gust's
own ports of E&L machine skills (Sophie rows marked h5 == -1) supply the
tier map and are kept as cross-checks on the name mapping.
"""
import json
from collections import Counter, defaultdict
from pathlib import Path, PurePosixPath

from extract_fallen_ruins_gameplay import Executable

SOURCE_SKILL_TABLE = 0xD51ED0
SOURCE_SKILL_SIZE = 0x60
SOURCE_SKILL_LIMIT = 1024
SOURCE_ACT_NAMES = 0xCF5240
SOPHIE_ACT_NAMES = 0xD861E0
SOPHIE_SKILL_TABLES = {"jp": 0xE7FE40, "en": 0xE94A80, "sc": 0xEA96C0, "tc": 0xEBE300}
SOPHIE_SKILL_SIZE = 0x70
SOPHIE_SKILL_COUNT = 0x2D5
SOPHIE_WORDS = 20
SLOT_WORDS = 6
SOURCE_SLOTS = (6, 12)
SOPHIE_SLOTS = (8, 14)
NO_EFFECT = -1

# E&L battle attributes (item_effect.xml tags) to Sophie ATT_A_* values.
# E&L 2 covers wind and lightning skills, and all three port pairs use
# THUN. E&L 3 (ELEMENT_EARTH) has no Sophie counterpart.
ATTRIBUTES = {
    -1: {"source": "ELEMENT_PHYSICS", "sophie": 0, "sophie_name": "ATT_A_PHY"},
    0: {"source": "ELEMENT_FIRE", "sophie": 4, "sophie_name": "ATT_A_FIRE"},
    1: {"source": "ELEMENT_WATER", "sophie": 5, "sophie_name": "ATT_A_ICE"},
    2: {"source": "ELEMENT_WIND", "sophie": 6, "sophie_name": "ATT_A_THUN"},
}
# Sophie skill word 3 (h3) is break damage: Sophie monster stat words 7 to
# 9 mirror the party break fields, and "High Break" skills carry larger
# values. E&L has no per-skill counterpart. The median h3/power ratio of
# 108 encounter-used Sophie enemy damage skills is 0.563 (IQR 0.42-0.75).
BREAK_PER_POWER = 0.563
# Effects handled by the shared power-based damage code in both games. The
# monster damage calibration in dusk_damage_model covers exactly these.
CALIBRATED_DAMAGE = frozenset({
    "ACT_ASSIST_ATTACK", "ACT_DAMAGE_COST_OVER", "ACT_DAMAGE_HP", "ACT_DAMAGE_HP_LEFT",
    "ACT_DAMAGE_IF_BADSTATUS", "ACT_DAMAGE_REDUCE", "ACT_DAMAGE_SPLASH", "ACT_DAMAGE_TARGET_LEFT",
    "ACT_DAMAGE_TIME_LEFT", "ACT_DAMEGE_BADSTATUS_LEFT", "ACT_DAMEGE_SIZE_LEFT", "ACT_DAMEGE_TIMECARD_NUM",
})


# E&L's effect switch (supported build): byte index table, dword offsets,
# and the shared power-damage handler.
SOURCE_SWITCH_INDEX = 0x1C0930
SOURCE_SWITCH_TARGETS = 0x1C0840
SOURCE_POWER_DAMAGE_HANDLER = 0x1BDF6D
# Sophie's switch is encrypted on disk; its classification was generated
# from a local decrypted dump and ships as ACT names only.
SOPHIE_BATTLE_ACTS = json.loads((Path(__file__).with_name("sophie_battle_acts.json")).read_text(encoding="utf-8"))
SOPHIE_NOOP_ACTS = frozenset(SOPHIE_BATTLE_ACTS["noop_acts"])
POWER_DAMAGE_SUBSTITUTE = "ACT_DAMAGE_HP"


def source_power_damage_acts(exe, names):
    """ACT names E&L routes through its power-damage handler."""
    group = set()
    for effect, name in enumerate(names):
        index = exe.data[exe.offset(SOURCE_SWITCH_INDEX + effect)]
        target, = exe.unpack("<I", exe.offset(SOURCE_SWITCH_TARGETS + index * 4))
        if target == SOURCE_POWER_DAMAGE_HANDLER:
            group.add(name)
    return group


def read_act_names(exe, table):
    """Read the ACT_* table until the first entry that is not an ACT name."""
    names = []
    while True:
        pointer, = exe.unpack("<Q", exe.offset(table + 8 * len(names)))
        try:
            name = exe.string(pointer)
        except (ValueError, UnicodeDecodeError):
            return names
        if not name.startswith("ACT_"):
            return names
        names.append(name)


def _text(exe, pointer):
    if not pointer:
        return ""
    try:
        return exe.string(pointer)
    except (ValueError, UnicodeDecodeError):
        offset = exe.offset(pointer - exe.base)
        return exe.data[offset:exe.data.index(0, offset)].decode("utf-8", "replace")


def read_source_skills(exe):
    """Read rows until the first record without both name pointers."""
    rows = {}
    for skill_id in range(SOURCE_SKILL_LIMIT):
        name, label, *words = exe.unpack("<2Q18i", exe.offset(SOURCE_SKILL_TABLE + skill_id * SOURCE_SKILL_SIZE))
        if not name or not label:
            return rows
        rows[skill_id] = {"name": _text(exe, name), "label": _text(exe, label), "words": words}
    raise ValueError("Source skill table has no terminator")


def read_sophie_skills(exe):
    rows = {}
    for skill_id in range(SOPHIE_SKILL_COUNT):
        name, label, *rest = exe.unpack("<2Q20i2Q", exe.offset(SOPHIE_SKILL_TABLES["en"] + skill_id * SOPHIE_SKILL_SIZE))
        rows[skill_id] = {"name": _text(exe, name), "label": _text(exe, label), "words": rest[:SOPHIE_WORDS],
                          "script": _text(exe, rest[SOPHIE_WORDS + 1])}
    return rows


def port_pairs(source, native):
    """Same-name pairs whose Sophie side carries the port signature."""
    by_name = defaultdict(list)
    for skill_id, row in source.items():
        if row["name"]:
            by_name[row["name"]].append(skill_id)
    pairs = []
    for sophie_id, row in native.items():
        words = row["words"]
        # Passives (type 0) carry -1 natively, so only active skills count as ports.
        if words[5] != -1 or words[0] == 0 or row["name"] not in by_name:
            continue
        for source_id in by_name[row["name"]]:
            src = source[source_id]["words"]
            if src[:3] == words[:3]:  # Same type, target, and wait: the same skill.
                pairs.append((source_id, sophie_id))
    return pairs


def derive_translation(source, native, source_acts, sophie_acts, source_power_damage):
    sophie_index = {name: index for index, name in enumerate(sophie_acts)}
    effects = {}
    for effect, name in enumerate(source_acts):
        if name in sophie_index:
            effects[effect] = {"sophie_effect": sophie_index[name], "name": name, "evidence": "ACT name",
                               "sophie_noop": name in SOPHIE_NOOP_ACTS}
        if name in source_power_damage and (name not in sophie_index or name in SOPHIE_NOOP_ACTS):
            # E&L power damage that Sophie would ignore keeps its damage natively.
            effects[effect] = {"sophie_effect": sophie_index[POWER_DAMAGE_SUBSTITUTE], "name": name,
                               "evidence": "E&L power-damage handler; Sophie switch ignores this ACT",
                               "substituted_act": POWER_DAMAGE_SUBSTITUTE, "sophie_noop": False}
    pairs = port_pairs(source, native)
    tiers = defaultdict(Counter)
    agreement = Counter()
    for source_id, sophie_id in pairs:
        src, dst = source[source_id]["words"], native[sophie_id]["words"]
        tiers[src[4]][dst[4]] += 1
        for a, b in zip(SOURCE_SLOTS, SOPHIE_SLOTS):
            if src[a] != NO_EFFECT and src[a] in effects and dst[b] != NO_EFFECT:
                agreement["agree" if effects[src[a]]["sophie_effect"] == dst[b] else "gust substituted"] += 1
    tier_map = {tier: counts.most_common(1)[0][0] for tier, counts in tiers.items()
                if len(counts) == 1 or counts.most_common(1)[0][1] > sum(counts.values()) // 2}
    return {
        "source_act_count": len(source_acts),
        "sophie_act_count": len(sophie_acts),
        "effects": effects,
        "unmatched_source_effects": {effect: name for effect, name in enumerate(source_acts)
                                     if effect not in effects},
        "source_power_damage_acts": sorted(source_power_damage),
        "attributes": ATTRIBUTES,
        "tiers": tier_map,
        "port_pairs": len(pairs),
        "port_agreement": dict(agreement),
    }


# Damage ACTs outside the power path whose handlers compute the same value
# in both games (compared in the disassembly).
SAME_FORMULA_DAMAGE = {
    "ACT_DAMAGE_PERCENT": "both games deal power% of the target's HP stat (E&L stat 3, Sophie stat 5)",
    "ACT_DAMAGE_TURN": "both games deal power * (100 + b * turn count) / 100",
}


def elemental_power_bonus(dmg_base, reference_def):
    """Power that restores E&L's DEF-free elemental damage at the reference DEF.

    Sophie applies DEF to every hit (its damage path never reads the
    attribute), while E&L elemental hits skip DEF. The calibrated shift is
    -DEF/4 at the reference DEF, so the missing damage is reference_def / 4.
    """
    return round(100 * (reference_def / 4) / dmg_base) if dmg_base else 0


def translate_skill(source_id, row, translation, script_path, user_calibration=None):
    src = row["words"]
    approximations = []
    words = [src[0], src[1], src[2], 0, 0, -1, 0, 0] + [NO_EFFECT, -1, 0, 0, 2, 2] * 2
    unresolved = []
    field_sources = ["source", "source", "source", "zero (no calibrated damage)", "unresolved", "port convention", "zero", "zero"]
    tier = translation["tiers"].get(src[4])
    if tier is None:
        unresolved.append({"field": "tier", "source_value": src[4]})
    else:
        words[4] = tier
        field_sources[4] = "port evidence"
    if any(src[index] for index in (3, 5)):
        unresolved.append({"field": "source header", "source_values": [src[3], src[5]]})

    for slot, (a, b) in enumerate(zip(SOURCE_SLOTS, SOPHIE_SLOTS)):
        effect, attribute, low, high, extra_a, extra_b = src[a:a + SLOT_WORDS]
        if effect == NO_EFFECT:
            # Empty slots keep their source filler, as Gust's ports do.
            words[b:b + SLOT_WORDS] = src[a:a + SLOT_WORDS]
            field_sources += ["source"] * SLOT_WORDS
            continue
        mapped = translation["effects"].get(effect)
        target = mapped["sophie_effect"] if mapped else NO_EFFECT
        name = mapped["name"] if mapped else translation["unmatched_source_effects"].get(effect)
        if mapped is None:
            unresolved.append({"field": f"slot{slot}.effect", "source_effect": effect, "act": name,
                               "reason": "no Sophie ACT with this name"})
        elif mapped.get("substituted_act"):
            approximations.append({"field": f"slot{slot}.effect", "act": name,
                                   "sophie_act": mapped["substituted_act"], "reason": mapped["evidence"]})
            name = mapped["substituted_act"]
        elif mapped["sophie_noop"] and src[0] != 0:
            unresolved.append({"field": f"slot{slot}.effect", "act": name,
                               "reason": "Sophie's battle switch ignores this ACT for active skills"})
        attribute_row = translation["attributes"].get(attribute)
        element, element_source = attribute, "source"
        if name in CALIBRATED_DAMAGE:
            if attribute_row is None:
                element_source = "unresolved"
                unresolved.append({"field": f"slot{slot}.attribute", "source_attribute": attribute,
                                   "reason": "E&L element has no Sophie attribute"})
            else:
                element, element_source = attribute_row["sophie"], "attribute name"
            if attribute != -1:
                if user_calibration is None:
                    unresolved.append({"field": f"slot{slot}.elemental_defense", "act": name,
                                       "reason": "no calibrated monster uses this skill"})
                else:
                    bonus = elemental_power_bonus(user_calibration["dmg_min"], user_calibration["reference_def"])
                    low, high = low + bonus, high + bonus
                    approximations.append({"field": f"slot{slot}.power", "added_power": bonus,
                                           "reason": "Sophie applies DEF to elemental hits; matched at the reference DEF",
                                           "dmg_base": user_calibration["dmg_min"],
                                           "reference_def": user_calibration["reference_def"]})
            if words[3] == 0:
                words[3] = round(BREAK_PER_POWER * (low + high) / 2)
                field_sources[3] = "Sophie enemy break convention"
                approximations.append({"field": "h3", "value": words[3],
                                       "reason": "break damage from the Sophie enemy break/power median"})
        elif name in SAME_FORMULA_DAMAGE:
            approximations.append({"field": f"slot{slot}.damage", "act": name,
                                   "reason": SAME_FORMULA_DAMAGE[name]})
        elif name and name.startswith(("ACT_DAMAGE", "ACT_DAMEGE")):
            unresolved.append({"field": f"slot{slot}.damage", "act": name, "source_range": [low, high],
                               "reason": "damage formula for this ACT is not compared between games"})
        words[b:b + SLOT_WORDS] = [target, element, low, high, extra_a, extra_b]
        field_sources += ["ACT name" if mapped else "unresolved", element_source] + ["source"] * 4
    return {
        "source_skill_id": source_id,
        "display_name": row["name"],
        "label": row["label"],
        "source_words": src,
        "words": words,
        "field_sources": field_sources,
        "script": script_path,
        "unresolved": unresolved,
        "approximations": approximations,
    }


def skill_user_calibration(manifest, skill_id):
    """Mean damage calibration of the monster variants that use a skill."""
    rows = []
    for monster_id, variants in manifest["sophie_combat_records"].items():
        for variant, record in zip(variants, manifest["sophie_monster_records"][monster_id]["variants"]):
            if any(move and move["source_skill_id"] == skill_id for move in variant["move_slots"]):
                rows.append(record["damage_calibration"])
    if not rows:
        return None
    return {"dmg_min": round(sum(row["dmg_min"] for row in rows) / len(rows)),
            "reference_def": rows[0]["reference_def"]}


def plan_skill_records(source, sophie, manifest):
    source_exe = Executable(source / "Atelier_Escha_and_Logy_EN.exe")
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    source_rows = read_source_skills(source_exe)
    source_acts = read_act_names(source_exe, SOURCE_ACT_NAMES)
    sophie_acts = read_act_names(exe, SOPHIE_ACT_NAMES)
    # Sophie appends ACT_MIX_* synthesis effects after its 320 battle effects.
    if len(source_acts) != 234 or len(sophie_acts) < 320:
        raise ValueError("ACT name tables do not match the supported builds")
    translation = derive_translation(source_rows, read_sophie_skills(exe), source_acts, sophie_acts,
                                     source_power_damage_acts(source_exe, source_acts))
    scripts = {}
    for variants in manifest["sophie_combat_records"].values():
        for variant in variants:
            for move in variant["move_slots"]:
                if move and move["source_script"]:
                    scripts.setdefault(move["source_skill_id"], move["source_script"])
    records = {}
    for skill_id in manifest["skills"]:
        source_id = int(skill_id)
        reference = scripts.get(source_id)
        script = f"skill/Dusk_{PurePosixPath(reference).name}" if reference else None
        records[skill_id] = translate_skill(source_id, source_rows[source_id], translation, script,
                                            skill_user_calibration(manifest, source_id))
    return records, translation


def pack_skill_image(skills):
    """Pack linked skills as a DSKL image: four localized 0x70-byte rows each.

    `skills` maps a Sophie skill ID to its planned record. The container
    matches the DMON image (header, row table, relocations, blob), so the
    loader shares one parser. Unused fifth row-table words are 0xFFFFFFFF.
    """
    import struct

    from plan_dusk_monster_records import _Image

    ids = sorted(skills)
    if not ids or ids != list(range(ids[0], ids[0] + len(ids))):
        raise ValueError("Appended skill IDs must be nonempty and contiguous")
    image = _Image()
    rows = []
    for skill_id in ids:
        record = skills[skill_id]
        name = image.string(record["display_name"])
        label = image.string(record["label"])
        description = image.string("")
        script = image.string(record["script"]) if record["script"] else None
        localized = []
        for _ in SOPHIE_SKILL_TABLES:
            row = image.add(b"\0" * SOPHIE_SKILL_SIZE)
            struct.pack_into(f"<{SOPHIE_WORDS}i", image.data, row + 0x10, *record["words"])
            image.pointer(row, name)
            image.pointer(row + 0x08, label)
            image.pointer(row + 0x60, description)
            image.pointer(row + 0x68, script)
            localized.append(row)
        rows.append(localized)
    image.align()
    relocations = sorted(image.relocations)
    output = bytearray(struct.pack("<4s5I", b"DSKL", 1, len(rows), ids[0], len(relocations), len(image.data)))
    for localized in rows:
        output.extend(struct.pack("<5I", *localized, 0xFFFFFFFF))
    output.extend(struct.pack(f"<{len(relocations)}I", *relocations))
    output.extend(image.data)
    return bytes(output)


def verify_skill_image(packed, skills, base=0x7FF000000000):
    """Load a packed skill image at a synthetic base and compare it with the plan."""
    import struct

    magic, version, count, first_id, relocation_count, size = struct.unpack_from("<4s5I", packed)
    if magic != b"DSKL" or version != 1 or count != len(skills):
        raise ValueError("Unexpected skill image header")
    cursor = struct.calcsize("<4s5I")
    table = [struct.unpack_from("<5I", packed, cursor + index * 20) for index in range(count)]
    cursor += count * 20
    relocations = struct.unpack_from(f"<{relocation_count}I", packed, cursor)
    blob = bytearray(packed[cursor + relocation_count * 4:])
    if len(blob) != size:
        raise ValueError("Skill image size differs")
    for at in relocations:
        value, = struct.unpack_from("<Q", blob, at)
        if value >= size:
            raise ValueError(f"Relocation at {at:#x} leaves the image")
        struct.pack_into("<Q", blob, at, base + value)

    def text(pointer):
        offset = pointer - base
        if not 0 <= offset < size:
            raise ValueError("Pointer leaves the image")
        return bytes(blob[offset:blob.index(0, offset)]).decode("utf-8")

    for index, skill_id in enumerate(range(first_id, first_id + count)):
        record = skills[skill_id]
        *rows, unused = table[index]
        if unused != 0xFFFFFFFF:
            raise ValueError(f"Skill {skill_id}: unexpected fifth row word")
        for row in rows:
            name, label, *rest = struct.unpack_from(f"<2Q{SOPHIE_WORDS}i2Q", blob, row)
            words, description, script = list(rest[:SOPHIE_WORDS]), rest[SOPHIE_WORDS], rest[SOPHIE_WORDS + 1]
            if (text(name) != record["display_name"] or text(label) != record["label"]
                    or words != record["words"] or text(description) != ""
                    or (text(script) if script else None) != record["script"]):
                raise ValueError(f"Skill {skill_id}: row differs")
    return {"skills": count, "relocations": relocation_count, "image_bytes": size}
