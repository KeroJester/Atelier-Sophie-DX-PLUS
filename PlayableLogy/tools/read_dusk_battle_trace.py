#!/usr/bin/env python3
"""Summarize candidate Sophie table references from an opt-in startup trace."""
import argparse
import csv
import hashlib
import json
import re
import struct
import subprocess
from tempfile import TemporaryDirectory
from pathlib import Path

from extract_fallen_ruins_gameplay import Executable


TABLE_BASES = {
    "formation": 0x8D7560,
    "formation_names": 0xD9A0A0,
    "monster_jp": 0xE59D00,
    "monster_en": 0xE5C950,
    "monster_sc": 0xE5F5A0,
    "monster_tc": 0xE621F0,
    "monster_names": 0xE64E40,
    "skill_jp": 0xE7FE40,
    "skill_en": 0xE94A80,
    "skill_sc": 0xEA96C0,
    "skill_tc": 0xEBE300,
}
SKILL_UPPER_BOUND = 0x2D4


def read_trace(path):
    groups = {}
    with path.open(encoding="ascii", newline="") as stream:
        for row in csv.DictReader(stream):
            opcode = int(row["opcode_rva"], 0)
            start = int(row["function_start"], 0)
            end = int(row["function_end"], 0)
            data = bytes.fromhex(row["instruction_bytes"])
            if (len(data) != 6 or not start <= opcode <= end - len(data)
                    or data[0] not in (0x8D, 0x8B, 0x89, 0x3B, 0x39)
                    or data[1] & 0xC7 != 0x05):
                raise ValueError(f"Invalid candidate instruction at {opcode:#x}")
            displacement, = struct.unpack_from("<i", data, 2)
            target = opcode + len(data) + displacement
            table = row["table"]
            offset = int(row["table_offset"], 0)
            if TABLE_BASES.get(table, -1) + offset != target:
                raise ValueError(f"Candidate table address differs at {opcode:#x}")
            key = (start, end)
            groups.setdefault(key, []).append({
                "table": table,
                "offset": offset,
                "instruction_rva": opcode,
                "target_rva": target,
                "expected_instruction": data.hex(),
                "displacement_rva": opcode + 2,
                "instruction_end_rva": opcode + len(data),
            })
    return [
        {"start_rva": start, "end_rva": end, "references": rows}
        for (start, end), rows in sorted(groups.items())
    ]


def skill_limit_candidates(groups, dumps):
    """Find existing skill-ID comparisons in known runtime function dumps."""
    results = []
    immediate = struct.pack("<I", SKILL_UPPER_BOUND)
    for function in groups:
        if not any(row["table"].startswith("skill_") for row in function["references"]):
            continue
        start = function["start_rva"]
        path = dumps / f"dump_{start:06x}.bin"
        if not path.is_file():
            continue
        data = path.read_bytes()[:function["end_rva"] - start]
        for offset in range(len(data) - 7):
            if (data[offset] != 0x81 or data[offset + 1] & 0xF8 != 0xF8
                    or data[offset + 2:offset + 6] != immediate
                    or data[offset + 6] not in (0x76, 0x77)):
                continue
            results.append({
                "function_start_rva": start,
                "compare_rva": start + offset,
                "immediate_rva": start + offset + 2,
                "expected_bytes": data[offset:offset + 8].hex(),
                "current_upper_bound": SKILL_UPPER_BOUND,
            })
    return results


def decode_runtime_dump(path, start, end, objdump):
    result = subprocess.run(
        [objdump, "-D", "-b", "binary", "-m", "i386:x86-64", "--insn-width=16",
         f"--adjust-vma={start:#x}", f"--stop-address={end:#x}", str(path)],
        check=True, capture_output=True, text=True,
    )
    instructions = {}
    for line in result.stdout.splitlines():
        match = re.match(r"^\s*([0-9a-f]+):\s*((?:[0-9a-f]{2} +)+)\s*(\S.*)$", line)
        if match:
            address, encoded, description = match.groups()
            instructions[int(address, 16)] = (bytes.fromhex(encoded), description)
    return instructions


def verify_instruction_boundaries(groups, limits, dumps, objdump):
    decoded = {}
    for group in groups:
        start, end = group["start_rva"], group["end_rva"]
        path = dumps / f"dump_{start:06x}.bin"
        if path.is_file():
            decoded[start] = decode_runtime_dump(path, start, end, objdump)
        instructions = decoded.get(start, {})
        for row in group["references"]:
            opcode = row["instruction_rva"]
            expected = bytes.fromhex(row["expected_instruction"])
            for instruction_start in (opcode, opcode - 1):
                data, description = instructions.get(instruction_start, (b"", ""))
                delta = opcode - instruction_start
                if (data[delta:] == expected and "%rip" in description
                        and len(data) == len(expected) + delta):
                    row["decoded_instruction_rva"] = instruction_start
                    row["decoded_instruction"] = description.split("#", 1)[0].strip()
                    break
    for limit in limits:
        instructions = decoded.get(limit["function_start_rva"], {})
        cursor = limit["compare_rva"]
        data, description = instructions.get(cursor, (b"", ""))
        branch, branch_text = instructions.get(cursor + len(data), (b"", ""))
        if (data + branch == bytes.fromhex(limit["expected_bytes"])
                and description.startswith("cmp") and "$0x2d4" in description
                and branch_text.startswith(("jbe", "ja "))):
            limit["decoded_compare"] = description
            limit["decoded_branch"] = branch_text
    return decoded


def decoded_table_limit_candidates(groups, decoded, counts):
    """Report table-sized compares next to unsigned bounds branches."""
    results = []
    for group in groups:
        start = group["start_rva"]
        instructions = decoded.get(start, {})
        families = {table_family_and_stride(row["table"])[0]
                    for row in group["references"] if "decoded_instruction_rva" in row}
        for address, (encoded, description) in instructions.items():
            match = re.match(r"cmp[a-z]*\s+\$0x([0-9a-f]+),%[a-z0-9]+$", description)
            if not match:
                continue
            value = int(match[1], 16)
            branch_address = address + len(encoded)
            branch_bytes, branch = instructions.get(branch_address, (b"", ""))
            if not branch.startswith(("ja ", "jae ", "jb ", "jbe ")):
                continue
            for family in sorted(families):
                count = counts[family]
                if value in (count - 1, count):
                    results.append({
                        "table_family": family,
                        "function_start_rva": start,
                        "compare_rva": address,
                        "compare_bytes": encoded.hex(),
                        "comparison_value": value,
                        "branch_rva": branch_address,
                        "branch": branch,
                        "branch_bytes": branch_bytes.hex(),
                    })
    return results


def table_family_and_stride(name):
    if name == "formation":
        return "encounter", 0x5C
    if name == "formation_names":
        return "encounter", 8
    if name == "monster_names":
        return "monster", 8
    if name.startswith("monster_"):
        return "monster", 0x38
    return "skill", 0x70


def simulate_table_relocation(groups, linked):
    """Compute a dry-run layout and displacement changes for captured LEA candidates."""
    original_counts = linked["vanilla_counts"]
    required_counts = linked["required_table_counts"]
    tables = {}
    cursor = 0x02000000  # Synthetic RVA for the offline displacement calculation.
    for name, original_rva in TABLE_BASES.items():
        family, stride = table_family_and_stride(name)
        original_count = original_counts[family]
        required_count = required_counts[family]
        if original_count <= 0 or required_count < original_count:
            raise ValueError(f"Invalid additive bounds for {family}")
        cursor = (cursor + 15) & ~15
        tables[name] = {
            "original_rva": original_rva,
            "synthetic_rva": cursor,
            "stride": stride,
            "original_count": original_count,
            "required_count": required_count,
            "preserved_prefix_bytes": original_count * stride,
            "appended_bytes": (required_count - original_count) * stride,
        }
        cursor += required_count * stride

    candidates = []
    for group in groups:
        for reference in group["references"]:
            if reference["offset"] != 0 or not reference["expected_instruction"].startswith("8d"):
                continue
            table = tables[reference["table"]]
            new_rva = table["synthetic_rva"]
            displacement = new_rva - reference["instruction_end_rva"]
            candidates.append({
                "table": reference["table"],
                "function_start_rva": group["start_rva"],
                "displacement_rva": reference["displacement_rva"],
                "expected_instruction": reference["expected_instruction"],
                "new_displacement_le": struct.pack("<i", displacement).hex(),
                "instruction_boundary_verified": "decoded_instruction_rva" in reference,
            })
    formation_rows = []
    pending_formations = []
    for encounter in linked["imports"]:
        index = encounter["encounter_id"]
        words = encounter["formation_words"]
        if len(words) != 23 or words[0] != index:
            raise ValueError(f"Invalid linked formation {index}")
        if any(word is None for word in words):
            pending_formations.append(index)
            continue
        if not original_counts["encounter"] <= index < required_counts["encounter"]:
            raise ValueError(f"Linked formation {index} overlaps the vanilla region or exceeds capacity")
        monster_ids = set(encounter["source_monster_to_sophie_id"].values())
        if any(word != -1 and word not in monster_ids for word in words[5:11:2]):
            raise ValueError(f"Linked formation {index} refers to an unassigned monster")
        formation_rows.append(words)
    return {
        "status": "offline relocation simulation",
        "tables": tables,
        "candidate_displacements": candidates,
        "formation_rows": formation_rows,
        "pending_formation_ids": pending_formations,
        "requires_instruction_and_caller_validation": True,
    }


def verify_relocated_dumps(simulation, groups, limits, linked, dumps, objdump):
    """Apply the synthetic plan to temporary code copies and disassemble the result."""
    by_function = {}
    for candidate in simulation["candidate_displacements"]:
        if candidate["instruction_boundary_verified"]:
            by_function.setdefault(candidate["function_start_rva"], [[], []])[0].append(candidate)
    for limit in limits:
        data = bytes.fromhex(limit["compare_bytes"])
        if len(data) == 6 and data[0] == 0x81 and data[1] & 0xF8 == 0xF8:
            by_function.setdefault(limit["function_start_rva"], [[], []])[1].append(limit)
    ends = {group["start_rva"]: group["end_rva"] for group in groups}
    verified = {"functions": 0, "table_references": 0, "bounds_checks": 0}

    with TemporaryDirectory(prefix="sophie-relocation-") as directory:
        for start, (references, bounds) in sorted(by_function.items()):
            original = (dumps / f"dump_{start:06x}.bin").read_bytes()
            code = bytearray(original)
            for row in references:
                delta = row["displacement_rva"] - start
                if code[delta - 2:delta + 4] != bytes.fromhex(row["expected_instruction"]):
                    raise ValueError(f"Table reference bytes changed at {start + delta:#x}")
                code[delta:delta + 4] = bytes.fromhex(row["new_displacement_le"])
            for bound in bounds:
                offset = bound["compare_rva"] - start
                if code[offset:offset + 6] != bytes.fromhex(bound["compare_bytes"]):
                    raise ValueError(f"Bounds check bytes changed at {bound['compare_rva']:#x}")
                family = bound["table_family"]
                new_value = (bound["comparison_value"] + linked["required_table_counts"][family]
                             - linked["vanilla_counts"][family])
                struct.pack_into("<I", code, offset + 2, new_value)
                bound["synthetic_comparison_value"] = new_value

            path = Path(directory) / "relocated.bin"
            path.write_bytes(code)
            instructions = decode_runtime_dump(path, start, ends[start], objdump)
            for row in references:
                rva = row["displacement_rva"]
                for address in (rva - 2, rva - 3):
                    data, description = instructions.get(address, (b"", ""))
                    if len(data) >= 6 and address + len(data) == rva + 4 and "%rip" in description:
                        displacement, = struct.unpack("<i", data[-4:])
                        if rva + 4 + displacement == simulation["tables"][row["table"]]["synthetic_rva"]:
                            break
                else:
                    raise ValueError(f"Relocated table reference did not decode at {rva:#x}")
                verified["table_references"] += 1
            for bound in bounds:
                address = bound["compare_rva"]
                data, _ = instructions.get(address, (b"", ""))
                old = bytes.fromhex(bound["compare_bytes"])
                original_branch = (bytes.fromhex(bound["branch_bytes"]), bound["branch"])
                if (data != old[:2] + struct.pack("<I", bound["synthetic_comparison_value"])
                        or instructions.get(bound["branch_rva"]) != original_branch):
                    raise ValueError(f"Relocated bounds check did not decode at {address:#x}")
                verified["bounds_checks"] += 1
            verified["functions"] += 1
    return verified


def verify_vanilla_table_prefixes(sophie, simulation):
    exe = Executable(sophie / "Atelier_Sophie_DX.exe")
    for name, table in simulation["tables"].items():
        start_rva = table["original_rva"]
        size = table["preserved_prefix_bytes"]
        start = exe.offset(start_rva)
        end = exe.offset(start_rva + size - 1) + 1
        if end - start != size:
            raise ValueError(f"Vanilla table {name} is not contiguous in the executable")
        table["vanilla_file_sha256"] = hashlib.sha256(exe.data[start:end]).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    parser.add_argument("--dumps", type=Path, help="Directory of existing runtime function dumps")
    parser.add_argument("--linked", type=Path, help="Linked import plan for an offline relocation simulation")
    parser.add_argument("--objdump", help="GNU objdump executable for runtime instruction verification")
    parser.add_argument("--sophie", type=Path, help="Sophie install for hashing vanilla table prefixes")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.objdump and args.dumps is None:
        parser.error("--objdump requires --dumps")
    if args.sophie is not None and args.linked is None:
        parser.error("--sophie requires --linked")
    groups = read_trace(args.trace)
    report = {"candidate_functions": groups}
    decoded = {}
    if args.dumps is not None:
        limits = skill_limit_candidates(groups, args.dumps)
        report["skill_limit_candidates"] = limits
        if args.objdump:
            decoded = verify_instruction_boundaries(groups, limits, args.dumps, args.objdump)
    if args.linked is not None:
        linked = json.loads(args.linked.read_text(encoding="utf-8"))
        simulation = simulate_table_relocation(groups, linked)
        if args.sophie is not None:
            verify_vanilla_table_prefixes(args.sophie, simulation)
        report["relocation_simulation"] = simulation
        if decoded:
            limits = decoded_table_limit_candidates(groups, decoded, linked["vanilla_counts"])
            report["decoded_table_limit_candidates"] = limits
            report["verified_relocation_round_trip"] = verify_relocated_dumps(
                simulation, groups, limits, linked, args.dumps, args.objdump,
            )
    with args.output.open("x", encoding="utf-8") as stream:
        json.dump(report, stream, indent=2)
        stream.write("\n")
    print(f"{len(groups)} candidate functions across "
          f"{len({r['table'] for g in groups for r in g['references']})} native tables")
    return 0 if groups else 1


if __name__ == "__main__":
    raise SystemExit(main())
