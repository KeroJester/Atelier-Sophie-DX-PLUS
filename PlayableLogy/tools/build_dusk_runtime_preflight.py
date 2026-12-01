#!/usr/bin/env python3
"""Encode a verified Sophie relocation dry run for the loader's startup preflight."""
import argparse
import json
import struct
from pathlib import Path


def encode_preflight(report):
    simulation = report["relocation_simulation"]
    tables = simulation["tables"]
    refs = [row for row in simulation["candidate_displacements"] if row["instruction_boundary_verified"]]
    bounds = [row for row in report["decoded_table_limit_candidates"] if "synthetic_comparison_value" in row]
    verified = report["verified_relocation_round_trip"]
    if not refs or not bounds or (len(refs), len(bounds)) != (
        verified["table_references"], verified["bounds_checks"],
    ):
        raise ValueError("The relocation report lacks a complete offline round-trip result")
    indices = {name: index for index, name in enumerate(tables)}
    formations = simulation["formation_rows"]
    output = bytearray(struct.pack("<4s5I", b"DBPF", 2, len(tables), len(refs), len(bounds), len(formations)))
    for table in tables.values():
        prefix = table["preserved_prefix_bytes"]
        output.extend(struct.pack("<3I", table["original_rva"], prefix, prefix + table["appended_bytes"]))
    for reference in refs:
        data = bytes.fromhex(reference["expected_instruction"])
        if len(data) != 6 or data[0] != 0x8D or data[1] & 0xC7 != 0x05:
            raise ValueError("Invalid table reference instruction")
        output.extend(struct.pack("<2I6s2x", reference["displacement_rva"] - 2,
                                  indices[reference["table"]], data))
    for bound in bounds:
        data = bytes.fromhex(bound["compare_bytes"])
        branch = bytes.fromhex(bound["branch_bytes"])
        short = len(branch) == 2 and branch[0] in (0x72, 0x73, 0x76, 0x77)
        near = len(branch) == 6 and branch[0] == 0x0F and branch[1] in (0x82, 0x83, 0x86, 0x87)
        if len(data) != 6 or data[0] != 0x81 or data[1] & 0xF8 != 0xF8 or not (short or near):
            raise ValueError("Invalid bounds compare or branch instruction")
        output.extend(struct.pack("<2I6s6sB3x", bound["compare_rva"], bound["synthetic_comparison_value"],
                                  data, branch, len(branch)))
    for words in formations:
        output.extend(struct.pack("<23i", *words))
    return bytes(output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    report = json.loads(args.report.read_text(encoding="utf-8"))
    with args.output.open("xb") as stream:
        stream.write(encode_preflight(report))


if __name__ == "__main__":
    main()
