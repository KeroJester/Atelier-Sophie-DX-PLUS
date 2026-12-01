#!/usr/bin/env python3
"""Read Fallen Ruins transition and gathering records from the local E&L DX executable."""
import json
import struct

# Table RVAs from the current Steam E&L DX executable.
MAP_TABLE = 0x799B80
FIELD_INFO_EN = 0x79C940
BGM_TABLE = 0x8963F0
GATHER_TABLE = 0x9FF410
GATHER_ROWS = 0x2AD * 3
AREA_IDS = range(93, 98)


class Executable:
    def __init__(self, path):
        self.data = path.read_bytes()
        pe, = self.unpack("<I", 0x3C)
        if self.data[pe:pe + 4] != b"PE\0\0":
            raise ValueError("Expected a PE executable")
        count, = self.unpack("<H", pe + 6)
        optional_size, = self.unpack("<H", pe + 20)
        self.base, = self.unpack("<Q", pe + 48)
        table = pe + 24 + optional_size
        self.sections = [self.unpack("<III", table + i * 40 + 12) for i in range(count)]

    def unpack(self, fmt, offset):
        return struct.unpack_from(fmt, self.data, offset)

    def offset(self, rva):
        for start, length, offset in self.sections:
            if start <= rva < start + length:
                return offset + rva - start
        raise ValueError(f"No file data for RVA {rva:#x}")

    def string(self, pointer):
        offset = self.offset(pointer - self.base)
        end = self.data.index(0, offset)
        return self.data[offset:end].decode("ascii")


def position(values):
    return [round(value, 3) for value in values]


def extract(exe):
    areas = {}
    for map_id in AREA_IDS:
        map_row = exe.offset(MAP_TABLE + map_id * 0x20)
        name_ptr, _, _, x, y, z = exe.unpack("<QQ4f", map_row)
        name = exe.string(name_ptr)
        if name != f"AREA_13_{map_id - AREA_IDS.start + 1:02}":
            raise ValueError(f"Unexpected source map at row {map_id}: {name}")

        info = exe.offset(FIELD_INFO_EN + map_id * 0x40)
        display_name_ptr, alternate_name_ptr = exe.unpack("<2Q", info + 0x30)
        bgm_id, = exe.unpack("<I", info + 4)
        bgm_ptr, = exe.unpack("<Q", exe.offset(BGM_TABLE + bgm_id * 0x38))
        gimmick_ptr, = exe.unpack("<Q", info + 0x20)
        cursor = exe.offset(gimmick_ptr - exe.base)
        transitions = []
        while True:
            kind, = exe.unpack("<i", cursor)
            if kind == -1:
                break
            if kind == 26:  # FIELDMAP_GIMMICK_TYPE_FIELDMAP_CHANGE_EX
                trigger_yaw, = exe.unpack("<f", cursor + 8)
                trigger = position(exe.unpack("<3f", cursor + 0x10))
                trigger_size = position(exe.unpack("<3f", cursor + 0x1C))
                prompt = cursor + 0x60
                if exe.unpack("<i", prompt)[0] != 19:
                    raise ValueError(f"Missing map-change prompt in {name}")
                prompt_size = position(exe.unpack("<3f", prompt + 0x1C))
                params, = exe.unpack("<Q", cursor + 0x48)
                destination, yaw, dx, dy, dz = exe.unpack("<i4f", exe.offset(params - exe.base))
                if destination not in AREA_IDS:
                    raise ValueError(f"Unexpected destination {destination} from {name}")
                transitions.append({
                    "trigger_xyz": trigger,
                    "trigger_size_xyz": trigger_size,
                    "prompt_size_xyz": prompt_size,
                    "trigger_yaw_degrees": trigger_yaw,
                    "destination": f"AREA_13_{destination - AREA_IDS.start + 1:02}",
                    "spawn_xyz": position((dx, dy, dz)),
                    "spawn_yaw_degrees": yaw,
                })
            cursor += 0x60

        gathering = []
        for index in range(GATHER_ROWS):
            row = exe.offset(GATHER_TABLE + index * 0x40)
            field_id, item_id = exe.unpack("<ii", row)
            if field_id == map_id:
                weight, = exe.unpack("<i", row + 0x20)
                gathering.append({"source_item_id": item_id, "weight": weight})

        areas[name] = {
            "display_name": exe.string(display_name_ptr),
            "alternate_display_name": exe.string(alternate_name_ptr),
            "default_spawn_xyz": position((x, y, z)),
            "music": exe.string(bgm_ptr),
            "transitions": transitions,
            "gathering_pool": gathering,
        }
    return areas


if __name__ == "__main__":
    from build_fallen_ruins import EL_DIR

    print(json.dumps(extract(Executable(EL_DIR / "Atelier_Escha_and_Logy.exe")), indent=2))
