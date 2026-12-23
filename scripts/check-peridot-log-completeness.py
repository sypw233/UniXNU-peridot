#!/usr/bin/env python3
"""Check continuity and coverage of a decoded peridot BootLog window.

The checker is intentionally read-only. It accepts either a raw window copied
from the unixnu partition or a directory created by read-sheng-log.py.
"""

import argparse
import importlib.util
import json
import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def load_reader():
    path = ROOT / "scripts/read-sheng-log.py"
    spec = importlib.util.spec_from_file_location("read_sheng_log", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def parse_slots(text):
    records = []
    for line in text.splitlines():
        match = re.match(r"#slot\s+(\d+)\s+t=(\d+)s\s+tag=(.*)$", line)
        if match:
            records.append(
                {
                    "sequence": int(match.group(1)),
                    "uptime_s": int(match.group(2)),
                    "tag": match.group(3),
                }
            )
    return records


def check_window(blob):
    reader = load_reader()
    original_header = reader.header(blob)
    recovered = False
    header_blob = blob
    if original_header["magic"] != b"SHLOG001":
        rebuilt = reader.recover_header(blob)
        if rebuilt is None:
            return {
                "complete": False,
                "header_present": False,
                "recovered_header": False,
                "reason": "missing header and no recoverable slot chain",
            }
        recovered = True
        header_blob = rebuilt + blob[reader.BLOCK :]

    header = reader.header(header_blob)
    records = []
    available_blocks = min(header["window_blocks"], len(blob) // reader.BLOCK)
    for physical in range(int(header["slot_count"])):
        block = int(header["slot_first"]) + physical * int(header["slot_blocks"])
        end = block + int(header["slot_blocks"])
        if end > available_blocks:
            break
        text = blob[block * reader.BLOCK : end * reader.BLOCK].split(b"\0", 1)[0]
        records.extend(parse_slots(text.decode(errors="replace")))
    by_sequence = {}
    for record in records:
        by_sequence.setdefault(record["sequence"], []).append(record)

    declared = int(header["slots_written"])
    count = int(header["slot_count"])
    first = max(0, declared - count)
    expected = list(range(first, declared))
    observed = sorted(by_sequence)
    missing = [sequence for sequence in expected if sequence not in by_sequence]
    duplicates = {
        str(sequence): len(items)
        for sequence, items in by_sequence.items()
        if len(items) > 1
    }
    uptime = [record["uptime_s"] for record in records if first <= record["sequence"] < declared]
    monotonic = all(left <= right for left, right in zip(uptime, uptime[1:]))

    heartbeat = reader.heartbeat(blob, header["boot_id"])
    result = {
        "complete": not recovered and not missing and not duplicates and monotonic,
        "header_present": original_header["magic"] == b"SHLOG001",
        "recovered_header": recovered,
        "boot_id": int(header["boot_id"]),
        "tag": header["tag"].split(b"\0", 1)[0].decode(errors="replace"),
        "slots_written": declared,
        "slot_count": count,
        "expected_first_sequence": first,
        "expected_last_sequence": declared - 1 if declared else -1,
        "observed_sequences": observed,
        "missing_sequences": missing,
        "duplicate_sequences": duplicates,
        "uptime_monotonic": monotonic,
        "uptime_first_s": uptime[0] if uptime else None,
        "uptime_last_s": uptime[-1] if uptime else None,
        "heartbeat_present": heartbeat is not None,
        "heartbeat_sequence": int(heartbeat["seq"]) if heartbeat else None,
        "heartbeat_round": int(heartbeat["round"]) if heartbeat else None,
        "heartbeat_stage": int(heartbeat["stage"]) if heartbeat else None,
    }
    if recovered:
        result["reason"] = "header recovered from slot chain"
    elif missing:
        result["reason"] = "slot sequence has gaps"
    elif duplicates:
        result["reason"] = "slot sequence has duplicates"
    elif not monotonic:
        result["reason"] = "slot uptime is not monotonic"
    else:
        result["reason"] = "complete contiguous slot coverage"
    return result


def load_input(path):
    if path.is_dir():
        candidates = sorted(path.glob("**/log.bin"))
        if not candidates:
            raise SystemExit(f"no log.bin found under {path}")
        path = candidates[-1]
    return path.read_bytes()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("input", type=Path, help="raw window.bin, log.bin, or decoded log directory")
    parser.add_argument("--json", type=Path, help="write the report to this path")
    args = parser.parse_args()
    report = check_window(load_input(args.input))
    text = json.dumps(report, indent=2, sort_keys=True) + "\n"
    if args.json:
        args.json.write_text(text)
    print(text, end="")
    raise SystemExit(0 if report["complete"] else 2)


if __name__ == "__main__":
    main()
