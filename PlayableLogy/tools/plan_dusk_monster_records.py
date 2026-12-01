"""Translate source monsters into native-layout Sophie monster records.

A Sophie monster row (0x38 bytes, one table per language) is
  +0x00 display name pointer
  +0x08 six header ints: family, large flag, two reward words, tier, reserved
  +0x20 monster-level script path pointer
  +0x28 drop record pointer (three 7-int drops and three trailing ints)
  +0x30 stat-variant list pointer
The E&L row (0x30 bytes) has the same name, header, drop, and stat fields
without the script pointer. Both games use the same family enumeration:
0 machines, 3 spirits, 4/5 beasts, 7 dragons, 8 story bosses.

Each Sophie stat variant is 0x80 bytes and the list ends at level -1:
  +0x00 24 ints (level, HP, ATK, DEF, SPD, then native-only fields)
  +0x60 AI bank, +0x68 14-entry move bank, +0x70 strength passives,
  +0x78 phase-transition rows (5 ints each, terminated by -1)
E&L variants are 0x50 bytes with the same phase-row shape at +0x48.
"""
import struct

from extract_fallen_ruins_gameplay import Executable
from dusk_damage_model import REFERENCE_DEF, SOPHIE_ATK_WORD, SOPHIE_DMG_WORDS, calibrate
from stage_dusk_combat import MOVE_BANK_SIZE, SOPHIE_MONSTER_COUNT

SOPHIE_MONSTER_TABLES = {"jp": 0xE59D00, "en": 0xE5C950, "sc": 0xE5F5A0, "tc": 0xE621F0}
SOPHIE_MONSTER_NAMES = 0xE64E40
MONSTER_ROW_SIZE = 0x38
VARIANT_SIZE = 0x80
VARIANT_WORDS = 24
DROP_WORDS = 24
DROP_SLOTS = 3
DROP_SLOT_WORDS = 7
EMPTY_DROP = (-1, 0, 0, 0, 1, 1, 1)
STRENGTH_WORDS = 8
PHASE_ROW_WORDS = 5
SOURCE_PHASE_POINTER = 0x48
SOPHIE_PHASE_POINTER = 0x78

# The existing probe verified these five stat fields in a live battle.
SOURCE_STAT_FIELDS = ("level", "hp", "atk", "def", "spd")
# The reference DEF suits an endgame party. Weaker encounters need their own.
ENDGAME_LEVEL = 60
# E&L stat words with no confirmed Sophie field. They block activation.
UNTRANSLATED_SOURCE_STATS = {5: "source field 5", 6: "resistance 1", 7: "resistance 2",
                             8: "resistance 3", 9: "resistance 4"}


def _string(exe, pointer):
    return exe.string(pointer) if pointer else None


def _words(exe, pointer, count):
    return list(exe.unpack(f"<{count}i", exe.offset(pointer - exe.base))) if pointer else None


def read_phase_rows(exe, pointer):
    if not pointer:
        return None
    rows = []
    offset = exe.offset(pointer - exe.base)
    for index in range(16):
        first, = exe.unpack("<i", offset + index * PHASE_ROW_WORDS * 4)
        if first == -1:
            return rows
        rows.append(list(exe.unpack(f"<{PHASE_ROW_WORDS}i", offset + index * PHASE_ROW_WORDS * 4)))
    raise ValueError(f"Unterminated phase-transition rows at {pointer:#x}")


# Phase condition 9 checks the HP percentage of one character: Sophie's
# Demon King checks CHARA_DEMONLORD_01 (85) and Luard checks
# CHARA_LASTBOSS_01 (89). In E&L, Flameu checks 86 and Regalveig 81, their
# primary actors. The row kinds (1 to 9) overlap in both games.
PHASE_CONDITION_CHARACTER_HP = 9


def translate_phase_rows(rows, actor_ids):
    """Remap character-HP conditions to Sophie actor IDs; None if any row cannot be."""
    translated = []
    for kind, condition, parameter, threshold, flag in rows:
        if condition != PHASE_CONDITION_CHARACTER_HP or parameter not in actor_ids:
            return None
        translated.append([kind, condition, actor_ids[parameter], threshold, flag])
    return translated


def read_native_monster(exe, monster_id):
    address = SOPHIE_MONSTER_TABLES["en"] + monster_id * MONSTER_ROW_SIZE
    name, *header, script, drops, stats = exe.unpack("<Q6iQQQ", exe.offset(address))
    internal, = exe.unpack("<Q", exe.offset(SOPHIE_MONSTER_NAMES + monster_id * 8))
    variants = []
    terminated = False
    offset = exe.offset(stats - exe.base)
    for index in range(16):
        base = offset + index * VARIANT_SIZE
        words = list(exe.unpack(f"<{VARIANT_WORDS}i", base))
        if words[0] == -1:
            terminated = True
            break
        pointers = exe.unpack("<4Q", base + 0x60)
        if any(pointer and not exe.base <= pointer < exe.base + 0x1000000 for pointer in pointers):
            # Reserve row 176 is the last stat block and has no terminator.
            break
        ai, moves, strength, phases = pointers
        variants.append({
            "words": words,
            "move_bank": _words(exe, moves, MOVE_BANK_SIZE),
            "strength_words": _words(exe, strength, STRENGTH_WORDS),
            "phase_rows": read_phase_rows(exe, phases),
            "has_ai": bool(ai),
        })
    return {
        "monster_id": monster_id,
        "display_name": _string(exe, name),
        "internal_name": _string(exe, internal),
        "header_words": header,
        "script": _string(exe, script),
        "drop_words": _words(exe, drops, DROP_WORDS),
        "variants": variants,
        "terminated": terminated,
    }


def native_default_strength(natives):
    """Return the strength passive row shared by most native variants."""
    counts = {}
    for monster in natives:
        if not monster["terminated"]:
            continue
        for variant in monster["variants"]:
            row = variant["strength_words"]
            if row is not None:
                counts[tuple(row)] = counts.get(tuple(row), 0) + 1
    row, count = max(counts.items(), key=lambda item: item[1])
    return list(row), count, sum(counts.values())


def encounter_monster_ids(exe):
    """Monster IDs placed by at least one vanilla Sophie encounter."""
    from plan_dusk_battle_records import MEMBER_ID_FIELDS, sophie_formations

    return {words[field] for _, _, words in sophie_formations(exe)
            for field in MEMBER_ID_FIELDS if words[field] >= 0}


def choose_template(natives, used, header, level):
    """Prefer an encounter-used native monster of the same family and size near the source level."""
    family, large = header[:2]
    live = [m for m in natives if m["terminated"] and m["monster_id"] in used]
    for rule, pool in (
        ("same family and size", [m for m in live if m["header_words"][:2] == [family, large]]),
        ("same size", [m for m in live if m["header_words"][1] == large]),
    ):
        if pool:
            best = min(pool, key=lambda m: (abs(m["variants"][0]["words"][0] - level), -m["monster_id"]))
            return best, rule
    raise ValueError("No native template monster is available")


def calibrated_words(template_words, source_words, reference_def):
    """Source level/HP/DEF/SPD, calibrated ATK and damage range, template rest."""
    calibration = calibrate(source_words[2], source_words[0], reference_def)
    words = list(template_words)
    words[:len(SOURCE_STAT_FIELDS)] = source_words[:len(SOURCE_STAT_FIELDS)]
    words[SOPHIE_ATK_WORD] = calibration["sophie_atk"]
    words[SOPHIE_DMG_WORDS[0]] = calibration["dmg_min"]
    words[SOPHIE_DMG_WORDS[1]] = calibration["dmg_max"]
    field_sources = (["source"] * len(SOURCE_STAT_FIELDS)
                     + ["native template"] * (VARIANT_WORDS - len(SOURCE_STAT_FIELDS)))
    for index in (SOPHIE_ATK_WORD, *SOPHIE_DMG_WORDS):
        field_sources[index] = "damage calibration"
    return words, field_sources, calibration


def plan_monster_records(source, sophie, manifest, reference_def=REFERENCE_DEF):
    source_exe = Executable(source / "Atelier_Escha_and_Logy_EN.exe")
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    natives = [read_native_monster(exe, monster_id) for monster_id in range(SOPHIE_MONSTER_COUNT)]
    used = encounter_monster_ids(exe)
    actor_ids = {int(source): binding["sophie_actor_id"]
                 for source, binding in manifest["scratch_actor_bindings"].items()
                 if binding.get("sophie_actor_id") is not None}
    strength, strength_count, strength_total = native_default_strength(natives)
    used_names = {m["internal_name"] for m in natives}
    records = {}
    for source_id, monster in manifest["monsters"].items():
        header = list(monster["monster_fields"])
        level = monster["variants"][0]["stat_header_words"][0]
        template, rule = choose_template(natives, used, header, level)
        template_words = template["variants"][0]["words"]
        internal = "MONSTER_DUSK_" + monster["monster_name"].removeprefix("MONSTER_")
        if internal in used_names:
            raise ValueError(f"Internal monster name {internal} collides with Sophie")
        unresolved = [
            {"field": "script", "reason": "monster-level script has no identified source counterpart; "
             "an empty path matches the tested reserve monster 176",
             "native_template_script": template["script"]},
            {"field": "display_names", "reason": "only the English source name is read",
             "languages": ["jp", "sc", "tc"]},
        ]
        source_drops = monster["drop_header_words"]
        source_drop_rows = [source_drops[i:i + 3] for i in range(0, len(source_drops), 3)]
        source_drop_rows = [row for row in source_drop_rows if row[0] != -1]
        if source_drop_rows:
            unresolved.append({"field": "drops", "reason": "source item IDs need a Sophie item mapping",
                               "source_rows": source_drop_rows})
        if family_pool := [m for m in natives if m["header_words"][0] == header[0]]:
            family_evidence = [m["display_name"] for m in family_pool][:4]
        else:
            family_evidence = []
            unresolved.append({"field": "header_words[0]", "reason": "source family is unused in Sophie"})

        variants = []
        for index, variant in enumerate(monster["variants"]):
            source_words = variant["stat_header_words"]
            words, field_sources, calibration = calibrated_words(template_words, source_words, reference_def)
            if source_words[0] < ENDGAME_LEVEL and reference_def == REFERENCE_DEF:
                unresolved.append({"field": f"variants[{index}].reference_def",
                                   "reason": "the default reference DEF suits an endgame party",
                                   "level": source_words[0], "reference_def": reference_def})
            untranslated = {name: source_words[field] for field, name in UNTRANSLATED_SOURCE_STATS.items()
                            if source_words[field]}
            if untranslated:
                unresolved.append({"field": f"variants[{index}].words",
                                   "reason": "source stat fields have no confirmed Sophie field",
                                   "source_values": untranslated})
            stat_offset = source_exe.offset(int(variant["stat_record_rva"], 16))
            phase_pointer, = source_exe.unpack("<Q", stat_offset + SOURCE_PHASE_POINTER)
            phase_rows = read_phase_rows(source_exe, phase_pointer)
            sophie_phase_rows = translate_phase_rows(phase_rows, actor_ids) if phase_rows else None
            if phase_rows and sophie_phase_rows is None:
                unresolved.append({"field": f"variants[{index}].phase_rows",
                                   "reason": "only character-HP conditions with bound actors translate",
                                   "source_rows": phase_rows})
            variants.append({
                "source_stat_record_rva": variant["stat_record_rva"],
                "words": words,
                "field_sources": field_sources,
                "damage_calibration": calibration,
                "strength_words": strength,
                "phase_rows": phase_rows,
                "sophie_phase_rows": sophie_phase_rows,
                "emit_phase_rows": sophie_phase_rows is not None,
            })
        records[source_id] = {
            "internal_name": internal,
            "display_names": {language: monster["display_name"] for language in SOPHIE_MONSTER_TABLES},
            "header_words": header,
            "header_evidence": {"layout": "shared row layout", "family_members_in_sophie": family_evidence},
            "native_template": {"monster_id": template["monster_id"], "display_name": template["display_name"],
                                "rule": rule, "variant_words": template_words},
            "script": "",
            "drop_words": [*(word for _ in range(DROP_SLOTS) for word in EMPTY_DROP), 0, 0, 0],
            "strength_evidence": f"{strength_count} of {strength_total} native variants",
            "variants": variants,
            "unresolved": unresolved,
        }
    return records


class _Image:
    """A position-independent blob with 64-bit relocations relative to its base."""

    def __init__(self):
        self.data = bytearray()
        self.relocations = []
        self.strings = {}

    def align(self, size=8):
        self.data.extend(b"\0" * (-len(self.data) % size))

    def add(self, data):
        self.align()
        offset = len(self.data)
        self.data.extend(data)
        return offset

    def string(self, text):
        if text not in self.strings:
            self.strings[text] = self.add(text.encode("utf-8") + b"\0")
        return self.strings[text]

    def pointer(self, at, target):
        if target is None:
            return
        struct.pack_into("<Q", self.data, at, target)
        self.relocations.append(at)


def encode_monster_image(monsters):
    """Encode linked monsters as rows plus side data.

    `monsters` maps a Sophie monster ID to a planned record whose variants
    include `skill_ids_by_move_slot` and optional `ai_bank` bytes. The
    loader adds the image base to every relocated quadword, then copies
    each row into the appended region of its table.
    """
    image = _Image()
    rows = []
    for monster_id in sorted(monsters):
        record = monsters[monster_id]
        drops = image.add(struct.pack(f"<{DROP_WORDS}i", *record["drop_words"]))
        variant_blocks = []
        for variant in record["variants"]:
            moves = image.add(struct.pack(f"<{MOVE_BANK_SIZE}i", *variant["skill_ids_by_move_slot"]))
            strength = image.add(struct.pack(f"<{STRENGTH_WORDS}i", *variant["strength_words"]))
            phases = None
            if variant.get("emit_phase_rows"):
                body = b"".join(struct.pack(f"<{PHASE_ROW_WORDS}i", *row) for row in variant["sophie_phase_rows"])
                phases = image.add(body + struct.pack("<i", -1))
            ai = None
            if variant.get("ai_bank") is not None:
                bank = variant["ai_bank"]
                ai = image.add(bank["data"])
                for relocation in bank["pointer_relocations"]:
                    image.pointer(ai + relocation["pointer_byte_offset"],
                                  ai + relocation["rule_list_byte_offset"])
            variant_blocks.append((variant["words"], ai, moves, strength, phases))
        stats = image.add(b"\0" * VARIANT_SIZE * (len(variant_blocks) + 1))
        for index, (words, ai, moves, strength, phases) in enumerate(variant_blocks):
            at = stats + index * VARIANT_SIZE
            struct.pack_into(f"<{VARIANT_WORDS}i", image.data, at, *words)
            for slot, target in enumerate((ai, moves, strength, phases)):
                image.pointer(at + 0x60 + slot * 8, target)
        struct.pack_into("<i", image.data, stats + len(variant_blocks) * VARIANT_SIZE, -1)
        script = image.string(record["script"]) if record["script"] is not None else None
        localized = {}
        for language in SOPHIE_MONSTER_TABLES:
            row = image.add(b"\0" * MONSTER_ROW_SIZE)
            struct.pack_into("<6i", image.data, row + 8, *record["header_words"])
            image.pointer(row, image.string(record["display_names"][language]))
            image.pointer(row + 0x20, script)
            image.pointer(row + 0x28, drops)
            image.pointer(row + 0x30, stats)
            localized[language] = row
        name_slot = image.add(b"\0" * 8)
        image.pointer(name_slot, image.string(record["internal_name"]))
        rows.append({"monster_id": monster_id, "rows": localized, "internal_name_slot": name_slot})
    image.align()
    return bytes(image.data), sorted(image.relocations), rows


def pack_monster_image(monsters):
    """Serialize the image for the loader: header, row table, relocations, blob."""
    data, relocations, rows = encode_monster_image(monsters)
    ids = [row["monster_id"] for row in rows]
    if not ids or ids != list(range(ids[0], ids[0] + len(ids))):
        raise ValueError("Appended monster IDs must be nonempty and contiguous")
    output = bytearray(struct.pack("<4s5I", b"DMON", 1, len(rows), ids[0],
                                   len(relocations), len(data)))
    for row in rows:
        output.extend(struct.pack("<5I", *(row["rows"][language] for language in SOPHIE_MONSTER_TABLES),
                                  row["internal_name_slot"]))
    output.extend(struct.pack(f"<{len(relocations)}I", *relocations))
    output.extend(data)
    return bytes(output)


def verify_monster_image(packed, monsters, base=0x7FF000000000):
    """Load a packed image at a synthetic base and compare every row with the plan."""
    magic, version, count, first_id, relocation_count, size = struct.unpack_from("<4s5I", packed)
    if magic != b"DMON" or version != 1 or count != len(monsters):
        raise ValueError("Unexpected monster image header")
    cursor = struct.calcsize("<4s5I")
    languages = tuple(SOPHIE_MONSTER_TABLES)
    table = [struct.unpack_from("<5I", packed, cursor + index * 20) for index in range(count)]
    cursor += count * 20
    relocations = struct.unpack_from(f"<{relocation_count}I", packed, cursor)
    cursor += relocation_count * 4
    blob = bytearray(packed[cursor:])
    if len(blob) != size:
        raise ValueError("Monster image size differs")
    for at in relocations:
        value, = struct.unpack_from("<Q", blob, at)
        if value >= size:
            raise ValueError(f"Relocation at {at:#x} leaves the image")
        struct.pack_into("<Q", blob, at, base + value)

    def at(pointer):
        if not base <= pointer < base + size:
            raise ValueError(f"Pointer {pointer:#x} leaves the image")
        return pointer - base

    def text(pointer):
        offset = at(pointer)
        return bytes(blob[offset:blob.index(0, offset)]).decode("utf-8")

    for index, monster_id in enumerate(range(first_id, first_id + count)):
        record = monsters[monster_id]
        *rows, name_slot = table[index]
        if text(struct.unpack_from("<Q", blob, name_slot)[0]) != record["internal_name"]:
            raise ValueError(f"Monster {monster_id}: internal name differs")
        stats_seen = set()
        for language, row in zip(languages, rows):
            name, *header, script, drops, stats = struct.unpack_from("<Q6iQQQ", blob, row)
            if text(name) != record["display_names"][language] or header != record["header_words"]:
                raise ValueError(f"Monster {monster_id}: {language} row differs")
            if (text(script) if script else None) != record["script"]:
                raise ValueError(f"Monster {monster_id}: script differs")
            if list(struct.unpack_from(f"<{DROP_WORDS}i", blob, at(drops))) != record["drop_words"]:
                raise ValueError(f"Monster {monster_id}: drops differ")
            stats_seen.add(stats)
        if len(stats_seen) != 1:
            raise ValueError(f"Monster {monster_id}: languages disagree on stat variants")
        stats = at(stats_seen.pop())
        for number, variant in enumerate([*record["variants"], None]):
            words = list(struct.unpack_from(f"<{VARIANT_WORDS}i", blob, stats + number * VARIANT_SIZE))
            if variant is None:
                if words[0] != -1:
                    raise ValueError(f"Monster {monster_id}: missing variant terminator")
                break
            ai, moves, strength, phases = struct.unpack_from("<4Q", blob, stats + number * VARIANT_SIZE + 0x60)
            if (words != variant["words"]
                    or list(struct.unpack_from(f"<{MOVE_BANK_SIZE}i", blob, at(moves)))
                    != variant["skill_ids_by_move_slot"]
                    or list(struct.unpack_from(f"<{STRENGTH_WORDS}i", blob, at(strength)))
                    != variant["strength_words"]):
                raise ValueError(f"Monster {monster_id}, variant {number + 1}: record differs")
            emit = bool(variant.get("emit_phase_rows"))
            if bool(phases) != emit:
                raise ValueError(f"Monster {monster_id}, variant {number + 1}: phase pointer differs")
            if emit:
                rows = variant["sophie_phase_rows"]
                offset = at(phases)
                actual = [list(struct.unpack_from(f"<{PHASE_ROW_WORDS}i", blob, offset + row * PHASE_ROW_WORDS * 4))
                          for row in range(len(rows))]
                end, = struct.unpack_from("<i", blob, offset + len(rows) * PHASE_ROW_WORDS * 4)
                if actual != rows or end != -1:
                    raise ValueError(f"Monster {monster_id}, variant {number + 1}: phase rows differ")
            bank = variant.get("ai_bank")
            if bool(ai) != (bank is not None):
                raise ValueError(f"Monster {monster_id}, variant {number + 1}: AI pointer differs")
            if bank is not None:
                offset = at(ai)
                data = bytes(blob[offset:offset + len(bank["data"])])
                for relocation in bank["pointer_relocations"]:
                    pointer, = struct.unpack_from("<Q", data, relocation["pointer_byte_offset"])
                    if at(pointer) != offset + relocation["rule_list_byte_offset"]:
                        raise ValueError(f"Monster {monster_id}: AI rule pointer differs")
                masked = bytearray(data)
                for relocation in bank["pointer_relocations"]:
                    struct.pack_into("<Q", masked, relocation["pointer_byte_offset"], 0)
                if bytes(masked) != bank["data"]:
                    raise ValueError(f"Monster {monster_id}: AI bank bytes differ")
    return {"monsters": count, "relocations": relocation_count, "image_bytes": size}
