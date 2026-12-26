#!/usr/bin/env python3
"""Summarize a peridot persistent diagnostic export without touching the device.

The input can be ``kernel.rings.txt`` from ``diag/files``, a legacy ``slots.txt``,
or a capture/export directory containing either file.  The parser keeps both a
compact structured view and the original rows, so an unknown future row is
still visible instead of being silently discarded.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
from pathlib import Path
import re
import struct
import sys
from typing import Any


ROLE_CHARS = ("L", "B", "S", "T", "U")
DEFAULT_ROLE_NAMES = (
    "launchd",
    "backboardd",
    "SpringBoard",
    "launchd_cache_loader",
    "prng_seedctl",
)

# BSD syscall numbers are positive values of arm64 x16.  Mach traps are
# negative.  The first group is the set useful during the current peridot
# bring-up; unknown numbers are preserved as syscall_N instead of guessed.
SYSCALL_NAMES = {
    92: "fcntl",
    153: "pread",
    244: "posix_spawn",
    294: "shared_region_check_np",
    414: "pread_nocancel",
    423: "__semwait_signal_nocancel",
    536: "shared_region_map_and_slide_2_np",
}
MACH_TRAP_NAMES = {
    -31: "mach_msg_trap",
    -32: "mach_msg_overwrite_trap",
    -47: "mach_msg2_trap",
}
DEFAULT_GRID_EVENTS = {
    0: "init_exec_zero",
    1: "_shared_region_check_np_before_vm_shared_region_start_address",
    2: "_shared_region_check_np_before_vm_shared_region_update_task",
    3: "_shared_region_check_np_before_copyout",
    4: "_shared_region_map_and_slide_2_np_before_shared_region_copyin",
    5: "_vm_shared_region_map_file_before_vm_shared_region_map_file_setup",
    6: "_vm_shared_region_map_file_before_vm_shared_region_slide",
    7: "_vm_shared_region_map_file_before_vm_shared_region_map_file_final",
    8: "_vm_shared_region_map_file_before_vm_map_seal",
    9: "_posix_spawn_before_IS_64BIT_PROCESS",
    10: "diagnostic_reserved",
    11: "check_294_ENOMEM",
    12: "map_536_return",
    13: "spawn_244_return",
}
DIAGNOSTIC_MARKERS = (
    "[peridot-init-signal]",
    "[peridot-ui-exit]",
    "[peridot-user-record]",
    "[user-record]",
    "[panic]",
    "Boot task failed:",
    "boot task failure:",
    "Panicking in 3 seconds.",
    "exclaves_boot failed:",
)
WATCHDOG_RESET_REASONS = {
    0xA11D0001: "idle",
    0xA11D0002: "absolute",
    0xA11D0003: "owned_mutex",
}
WATCHDOG_HEADER_OFFSET = 164
WATCHDOG_HEADER = struct.Struct("<7I")
WATCHDOG_HEADER_FIELDS = (
    "flags",
    "event",
    "commit",
    "shown",
    "reset",
    "heartbeat",
    "last",
)


def _load_shared_cache_module() -> Any:
    path = Path(__file__).resolve().with_name("peridot_shared_cache.py")
    name = "peridot_shared_cache_for_trace_report"
    spec = importlib.util.spec_from_file_location(
        name,
        path,
    )
    if spec is None or spec.loader is None:
        raise ImportError(f"cannot load shared-cache resolver: {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def trap_name(number: int | None) -> str | None:
    """Return the stable name for a trap number, retaining unknown values."""
    if number is None:
        return None
    if number >= 0:
        return SYSCALL_NAMES.get(number, f"syscall_{number}")
    return MACH_TRAP_NAMES.get(number, f"mach_trap_{-number}")


def _hex_value(value: str) -> str:
    text = value.strip()
    if text.lower().startswith("0x"):
        text = text[2:]
    return f"0x{text.lower()}"


def _int_value(value: str) -> int:
    text = value.strip()
    try:
        return int(text, 0)
    except ValueError:
        # Thread-state codes may be printed as a single hex letter (st=d).
        if re.fullmatch(r"[0-9a-fA-F]+", text):
            return int(text, 16)
        raise


def _field_map(text: str) -> dict[str, str]:
    return dict(re.findall(r"([A-Za-z_][A-Za-z0-9_/+.-]*)=([^\s]+)", text))


def _grid_event_names(entry: dict[str, Any] | None) -> dict[int, str]:
    events = dict(DEFAULT_GRID_EVENTS)
    if not isinstance(entry, dict):
        return events
    configured = entry.get("grid_events")
    if not isinstance(configured, dict):
        return events
    for key, value in configured.items():
        try:
            index = int(key)
        except (TypeError, ValueError):
            continue
        if 0 <= index < 14 and isinstance(value, str) and value:
            events[index] = value
    return events


def _watchdog_checkpoints(
    word: int,
    events: dict[int, str],
) -> tuple[list[str], int]:
    checkpoints = [
        events[index]
        for index in sorted(events)
        if word & (1 << (index + 2))
    ]
    known_mask = 0
    for index in events:
        if 0 <= index < 14:
            known_mask |= 1 << index
    event_mask = (word >> 2) & 0x3FFF
    return checkpoints, event_mask & ~known_mask


def _parse_watchdog_row(line: str) -> dict[str, Any] | None:
    if not line.startswith("WD "):
        return None
    fields = _field_map(line[3:])
    names = ("flags", "event", "commit", "shown", "reset", "heartbeat", "last")
    try:
        parsed = {name: int(fields[name], 0) for name in names}
    except (KeyError, ValueError):
        return {"raw": line}
    parsed["raw"] = line
    return parsed


def _decode_watchdog(
    raw: dict[str, Any] | None,
    entry: dict[str, Any] | None,
    source: str,
) -> dict[str, Any] | None:
    if raw is None:
        return None
    if "flags" not in raw:
        return {"source": source, **raw}
    flags = int(raw.get("flags", 0))
    words = {
        name: int(raw.get(name, 0))
        for name in ("event", "commit", "shown", "reset", "heartbeat", "last")
    }
    events = _grid_event_names(entry)
    event_checkpoints, event_unknown = _watchdog_checkpoints(words["event"], events)
    commit_checkpoints, commit_unknown = _watchdog_checkpoints(
        words["commit"], events
    )
    shown_checkpoints, shown_unknown = _watchdog_checkpoints(
        words["shown"], events
    )
    last_checkpoints, last_unknown = _watchdog_checkpoints(words["last"], events)
    pending = [
        name
        for index, name in sorted(events.items())
        if (words["event"] & (1 << (index + 2)))
        and not (words["commit"] & (1 << (index + 2)))
    ]
    reset_reason = words["reset"]
    return {
        "source": source,
        "raw": raw.get("raw"),
        "flags": flags,
        "present": bool(flags & 1),
        "stable": bool(flags & 2),
        "event_word": words["event"],
        "commit_word": words["commit"],
        "shown_word": words["shown"],
        "reset_reason": reset_reason,
        "reset_reason_name": WATCHDOG_RESET_REASONS.get(
            reset_reason, "unknown" if reset_reason else None
        ),
        "heartbeat": words["heartbeat"],
        "last_grid": words["last"],
        "event_checkpoints": event_checkpoints,
        "commit_checkpoints": commit_checkpoints,
        "shown_checkpoints": shown_checkpoints,
        "last_grid_checkpoints": last_checkpoints,
        "pending_checkpoints": pending,
        "commit_highest_checkpoint": (
            commit_checkpoints[-1] if commit_checkpoints else None
        ),
        "shown_highest_checkpoint": (
            shown_checkpoints[-1] if shown_checkpoints else None
        ),
        "last_grid_highest_checkpoint": (
            last_checkpoints[-1] if last_checkpoints else None
        ),
        "commit_unknown_event_bits": commit_unknown,
        "event_unknown_event_bits": event_unknown,
        "shown_unknown_event_bits": shown_unknown,
        "last_grid_unknown_event_bits": last_unknown,
        "commit_tag_byte": (words["commit"] >> 24) & 0xFF,
        "commit_aux_byte": (words["commit"] >> 16) & 0xFF,
        "event_matches_commit": words["event"] == words["commit"],
        "shown_matches_commit": words["shown"] == words["commit"],
        "heartbeat_low2": words["heartbeat"] & 3,
        "commit_low2": words["commit"] & 3,
        "heartbeat_matches_commit": (
            (words["heartbeat"] & 3) == (words["commit"] & 3)
        ),
    }


def _role_names(entry: dict[str, Any] | None) -> tuple[list[str], list[str]]:
    """Return five slot names and any notes about the metadata source."""
    names = list(DEFAULT_ROLE_NAMES)
    notes: list[str] = []
    if not isinstance(entry, dict):
        return names, notes

    args = entry.get("kernel_args")
    if isinstance(args, list):
        args = " ".join(str(item) for item in args)
    if isinstance(args, str):
        for boot_arg, index in (
            ("boot-ui-focus", 1),
            ("boot-ui-focus2", 2),
            ("boot-ui-focus3", 3),
            ("boot-ui-focus4", 4),
        ):
            match = re.search(rf"(?:^|\s){re.escape(boot_arg)}=(\S+)", args)
            if match:
                names[index] = match.group(1)

    configured = entry.get("trace_roles")
    if isinstance(configured, list):
        for index, value in enumerate(configured[: len(names)]):
            if isinstance(value, str) and value:
                names[index] = value
        if len(configured) < len(names):
            notes.append(
                f"entry.json trace_roles has {len(configured)} entries; "
                "remaining roles use boot arguments or defaults"
            )
        elif len(configured) > len(names):
            notes.append(
                f"entry.json trace_roles has {len(configured)} entries; "
                f"only the first {len(names)} slots are representable"
            )
    elif isinstance(configured, dict):
        for slot_index, char in enumerate(ROLE_CHARS):
            value = configured.get(char, configured.get(str(slot_index)))
            if isinstance(value, str) and value:
                names[slot_index] = value
    else:
        notes.append(
            "entry.json has no usable trace_roles; role names use boot "
            "arguments and defaults"
        )
    return names, notes


def _new_snapshot(names: list[str]) -> dict[str, Any]:
    roles: dict[str, dict[str, Any]] = {}
    for slot, (char, name) in enumerate(zip(ROLE_CHARS, names)):
        roles[char] = {
            "slot": slot,
            "char": char,
            "name": name,
            "present": False,
            "pid": None,
            "cache_slide": None,
            "image": None,
            "pc": None,
            "lr": None,
            "fperr": None,
            "last_observed": False,
            "peer": None,
            "peer_code": None,
            "trap_number": None,
            "trap_name": None,
            "registers": {},
            "frames": [],
            "kernel_state": None,
            "kernel_hint": None,
            "kernel_priority": None,
            "kernel_event": None,
            "kernel_frames": [],
            "thread_groups": [],
            "other_rows": [],
            "hot_rows": [],
            "raw_rows": [],
        }
    return {
        "boot": {
            "length": None,
            "first32": None,
            "last32": None,
            "full": None,
            "source": None,
        },
        "autoreset": None,
        "watchdog": None,
        "process_sample": None,
        "processes": [],
        "roles": roles,
        "hot_rows": [],
        "markers": {
            "process_sample": False,
            "user_stacks": False,
            "user_hot": False,
            "legacy_stacks_tag": False,
            "legacy_hot_tag": False,
        },
    }


def _parse_boot_header(line: str, snapshot: dict[str, Any]) -> bool:
    match = re.match(
        r"^# boot-args seen by the kernel:\s+length\s+(\d+)\s+"
        r"first32\s+\[([^\]]*)\]\s+last32\s+\[([^\]]*)\]\s*$",
        line,
    )
    if not match:
        return False
    snapshot["boot"].update(
        length=int(match.group(1)),
        first32=match.group(2),
        last32=match.group(3),
    )
    return True


def _parse_autoreset(line: str) -> dict[str, Any]:
    raw = line.split(":", 1)[1].strip()
    values = dict(re.findall(r"([A-Za-z_][A-Za-z0-9_]*)=([^\s]+)", raw))

    def seconds(name: str) -> int | None:
        value = values.get(name)
        if value is None:
            return None
        match = re.fullmatch(r"(-?\d+)s?", value)
        return int(match.group(1)) if match else None

    def integer(name: str) -> int | None:
        value = values.get(name)
        return int(value) if value and re.fullmatch(r"-?\d+", value) else None

    return {
        "raw": raw,
        "armed_seconds": seconds("armed"),
        "probe_ok": integer("probe_ok"),
        "tried": integer("tried"),
        "tried_at_seconds": seconds("tried_at"),
        "held_by_write_errors": integer("held_by_write_errors"),
        "diag_export_at_seconds": seconds("diag_export_at"),
        "now_seconds": seconds("now"),
    }


def _parse_process_sample(line: str) -> dict[str, int] | None:
    match = re.match(
        r"^# process sample:\s+passes=(\d+)\s+seen=(\d+)\s+"
        r"attempts=(\d+)\s+busy=(\d+)",
        line,
    )
    if not match:
        return None
    return {
        "passes": int(match.group(1)),
        "seen": int(match.group(2)),
        "attempts": int(match.group(3)),
        "busy": int(match.group(4)),
    }


def _parse_process(line: str) -> dict[str, Any]:
    match = re.match(r"^PROC(\d+)\s+(.*)$", line)
    if not match:
        return {"raw": line}
    slot = int(match.group(1))
    text = match.group(2).strip()
    pid_match = re.search(r"\bp(-?\d+)\b", text)
    name = text.split()[0].rstrip(":") if text else ""
    process: dict[str, Any] = {
        "slot": slot,
        "name": name,
        "pid": int(pid_match.group(1)) if pid_match else None,
        "text": text,
        "raw": line,
    }
    for token, key in (
        ("n", "threads"),
        ("r", "running_threads"),
        ("w", "waiting_threads"),
        ("b", "busy_threads"),
        ("t", "sampled_threads"),
    ):
        value_match = re.search(rf"(?:^|\s){token}(\d+)\b", text)
        if value_match:
            process[key] = int(value_match.group(1))
    state_match = re.search(r"(?:^|\s)s([0-9a-fA-F]+)/(\d+)\b", text)
    if state_match:
        process["state"] = _hex_value(state_match.group(1))
        process["priority"] = int(state_match.group(2))
    for token, key in (
        ("W", "wait_event"),
        ("C", "continuation"),
        ("U", "user_pc"),
    ):
        value_match = re.search(rf"(?:^|\s){token}([0-9a-fA-F]+)\b", text)
        if value_match:
            process[key] = _hex_value(value_match.group(1))
    slide_match = re.search(r"(?:^|\s)\+([0-9a-fA-F]+)\b", text)
    if slide_match:
        process["cache_slide"] = _hex_value(slide_match.group(1))
    return process


def _parse_stk(line: str, role: dict[str, Any]) -> None:
    rest = line[4:]
    role["raw_rows"].append(line)
    role["present"] = True
    fields = _field_map(rest)
    if "last" in fields:
        role["last_observed"] = _int_value(fields["last"]) == 1

    if rest.startswith("#"):
        parsed_group = False
        group_match = re.match(r"^#(\d+)(\+)?\s+(.*)$", rest)
        if group_match:
            group_index = int(group_match.group(1))
            continuation = bool(group_match.group(2))
            body = group_match.group(3)
            group = next(
                (
                    item
                    for item in reversed(role["thread_groups"])
                    if item.get("index") == group_index
                ),
                None,
            )
            if continuation:
                frames = [
                    _hex_value(token)
                    for token in body.split()
                    if re.fullmatch(r"[0-9a-fA-F]+", token)
                ]
                if group is None:
                    group = {
                        "index": group_index,
                        "threads": None,
                        "peer_pid": None,
                        "peer_name": "",
                        "pc": None,
                        "lr": None,
                        "frames": [],
                    }
                    role["thread_groups"].append(group)
                group["frames"].extend(frames)
                parsed_group = True
            else:
                header = re.match(
                    r"^x(\d+)\s+p(-?\d+)\((.*?)\)\s+([0-9a-fA-F]+)\s+"
                    r"([0-9a-fA-F]+)(?:\s+(.*))?$",
                    body,
                )
                if header:
                    frames = [
                        _hex_value(token)
                        for token in (header.group(6) or "").split()
                        if re.fullmatch(r"[0-9a-fA-F]+", token)
                    ]
                    role["thread_groups"].append(
                        {
                            "index": group_index,
                            "threads": int(header.group(1)),
                            "peer_pid": int(header.group(2)),
                            "peer_name": header.group(3),
                            "pc": _hex_value(header.group(4)),
                            "lr": _hex_value(header.group(5)),
                            "frames": frames,
                        }
                    )
                    parsed_group = True
        if not parsed_group:
            role["other_rows"].append(line)
        return

    body = rest.strip()
    kernel_frames_match = re.match(r"^K\d+\s+(.+)$", body)
    if kernel_frames_match:
        tokens = kernel_frames_match.group(1).split()
        if all(re.fullmatch(r"[0-9a-fA-F]+", token) for token in tokens):
            role["kernel_frames"].extend(_hex_value(token) for token in tokens)
            return
    if body == "K" or body.startswith("K "):
        values = _field_map(body[2:])
        if "st" in values:
            role["kernel_state"] = _hex_value(values["st"])
        if "hint" in values:
            role["kernel_hint"] = _int_value(values["hint"])
        if "pri" in values:
            role["kernel_priority"] = _int_value(values["pri"])
        if "ev" in values:
            role["kernel_event"] = _hex_value(values["ev"])
        return

    frame_match = re.match(r"^(\d+)\s+(.+)$", body)
    if frame_match and not body.startswith("trap="):
        tokens = frame_match.group(2).split()
        if all(re.fullmatch(r"[0-9a-fA-F]+", token) for token in tokens):
            role["frames"].extend(_hex_value(token) for token in tokens)
            return

    if body.startswith("trap="):
        values = fields
        if "trap" in values:
            number = int(values["trap"])
            role["trap_number"] = number
            role["trap_name"] = trap_name(number)
        for key in ("x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7"):
            if key in values:
                role["registers"][key] = _hex_value(values[key])
        return

    values = fields
    if "pc" in values or "lr" in values:
        pid_match = re.search(r"\bp(-?\d+)\b", body)
        if pid_match:
            role["pid"] = int(pid_match.group(1))
        if "cache" in body:
            match = re.search(r"\bcache\+([0-9a-fA-F]+)", body)
            if match:
                role["cache_slide"] = _hex_value(match.group(1))
        for key in ("image", "pc", "lr"):
            if key in values:
                role[key] = _hex_value(values[key])
        for key in ("fperr",):
            if key in values:
                role[key] = _int_value(values[key])
        peer_match = re.search(r"\bpeer=(-?\d+)/e(\d+)", body)
        if peer_match:
            role["peer"] = int(peer_match.group(1))
            role["peer_code"] = int(peer_match.group(2))
        return

    # Older traces can contain the short "STKL <name> pN cache+... image=..."
    # row emitted with detail=0.  It still identifies the role and pid.
    fallback = re.search(
        r"^(\S+)\s+p(-?\d+)\s+cache\+([0-9a-fA-F]+)\s+image=([0-9a-fA-F]+)",
        body,
    )
    if fallback:
        role["pid"] = int(fallback.group(2))
        role["cache_slide"] = _hex_value(fallback.group(3))
        role["image"] = _hex_value(fallback.group(4))
        role["observed_name"] = fallback.group(1)
        return
    role["other_rows"].append(line)


def _parse_hot_row(
    line: str,
    role_char: str | None,
    inherited_pid: int | None,
) -> dict[str, Any]:
    row: dict[str, Any] = {
        "kind": None,
        "role": role_char,
        "raw": line,
    }
    if line.startswith("HOT+"):
        row["kind"] = "HOT+"
        parts = line.split()
        if len(parts) >= 2:
            row["tid"] = _hex_value(parts[1])
        row["frames"] = [
            _hex_value(token)
            for token in parts[2:]
            if re.fullmatch(r"[0-9a-fA-F]+", token)
        ]
        row["pid"] = inherited_pid
        return row

    if line.startswith("HOTK"):
        row["kind"] = "HOTK"
        match = re.match(r"^HOTK\s+([0-9a-fA-F]+)\s+(.*)$", line)
        if match:
            row["tid"] = _hex_value(match.group(1))
            body = match.group(2)
            values = _field_map(body)
            for key in ("st", "hint", "pri"):
                if key in values:
                    row[key] = _int_value(values[key])
            if "ev" in values:
                row["event"] = _hex_value(values["ev"])
            event = re.search(r"\bev=[0-9a-fA-F]+\s+(.*)$", body)
            if event:
                row["kernel_frames"] = [
                    _hex_value(token)
                    for token in event.group(1).split()
                    if re.fullmatch(r"[0-9a-fA-F]+", token)
                ]
        row["pid"] = inherited_pid
        return row

    if line.startswith("HOTR"):
        row["kind"] = "HOTR"
        match = re.match(r"^HOTR\s+([0-9a-fA-F]+)\s+(.*)$", line)
        if match:
            row["tid"] = _hex_value(match.group(1))
            values = _field_map(match.group(2))
            if "trap" in values:
                number = int(values["trap"])
                row["trap_number"] = number
                row["trap_name"] = trap_name(number)
            row["registers"] = {
                key: _hex_value(values[key])
                for key in ("x0", "x1", "x2", "x3", "x4", "x5")
                if key in values
            }
        row["pid"] = inherited_pid
        return row

    match = re.match(r"^(HOT|TRP|CPU)([LBSTU])\s+(.*)$", line)
    if not match:
        row["raw"] = line
        return row
    row["kind"] = match.group(1)
    row["role"] = match.group(2)
    body = match.group(3)
    values = _field_map(body)
    pid_match = re.match(r"^p(\d+)\b", body)
    if pid_match:
        row["pid"] = int(pid_match.group(1))
    if "tid" in values:
        row["tid"] = _hex_value(values["tid"])
    if "sw/s" in values:
        row["switches_per_second"] = _int_value(values["sw/s"])
    if "cpu" in values and "/" in values["cpu"]:
        numerator, denominator = values["cpu"].split("/", 1)
        row["cpu_permille"] = int(numerator)
        row["cpu_denominator"] = int(denominator)
    if "peer" in values:
        row["peer"] = _int_value(values["peer"])
    for key in ("pc", "lr"):
        if key in values:
            row[key] = _hex_value(values[key])
    if "lr" in values:
        lr_match = re.search(r"\blr=[0-9a-fA-F]+\s+(.*)$", body)
        if lr_match:
            row["frames"] = [
                _hex_value(token)
                for token in lr_match.group(1).split()
                if re.fullmatch(r"[0-9a-fA-F]+", token)
            ]
    return row


def _parse_single_snapshot(text: str, names: list[str]) -> dict[str, Any]:
    snapshot = _new_snapshot(names)
    last_hot_role: str | None = None
    last_hot_pid: int | None = None

    for line in text.splitlines():
        if _parse_boot_header(line, snapshot):
            continue
        if line.startswith("# autoreset:"):
            snapshot["autoreset"] = _parse_autoreset(line)
            continue
        watchdog = _parse_watchdog_row(line)
        if watchdog is not None:
            snapshot["watchdog"] = watchdog
            continue
        sample = _parse_process_sample(line)
        if sample is not None:
            snapshot["process_sample"] = sample
            snapshot["markers"]["process_sample"] = True
            continue
        if line.startswith("PROC"):
            snapshot["processes"].append(_parse_process(line))
            continue
        if line.startswith("# user stacks:"):
            snapshot["markers"]["user_stacks"] = True
            continue
        if line.startswith("# user hot/trapped threads:"):
            snapshot["markers"]["user_hot"] = True
            continue
        if line == "[stacks]":
            snapshot["markers"]["legacy_stacks_tag"] = True
            continue
        if line == "[hot]":
            snapshot["markers"]["legacy_hot_tag"] = True
            continue

        stk = re.match(r"^STK([LBSTU])(.*)$", line)
        if stk:
            char = stk.group(1)
            _parse_stk(line, snapshot["roles"][char])
            continue

        if line.startswith(("HOT+", "HOTK", "HOTR")):
            row = _parse_hot_row(line, last_hot_role, last_hot_pid)
            snapshot["hot_rows"].append(row)
            if row.get("role") in snapshot["roles"]:
                snapshot["roles"][row["role"]]["hot_rows"].append(row)
            continue

        hot = re.match(r"^(HOT|TRP|CPU)([LBSTU])\s+", line)
        if hot:
            last_hot_role = hot.group(2)
            row = _parse_hot_row(line, last_hot_role, last_hot_pid)
            if row.get("pid") is not None:
                last_hot_pid = row["pid"]
            snapshot["hot_rows"].append(row)
            snapshot["roles"][last_hot_role]["hot_rows"].append(row)

    return snapshot


def _slot_blocks(text: str) -> list[tuple[int | None, str | None, str]]:
    matches = list(re.finditer(r"^#slot\s+(\d+)\s+t=([^\s]+)", text, re.MULTILINE))
    if not matches:
        return [(None, None, text)]
    blocks: list[tuple[int | None, str | None, str]] = []
    for index, match in enumerate(matches):
        end = matches[index + 1].start() if index + 1 < len(matches) else len(text)
        blocks.append((int(match.group(1)), match.group(2), text[match.start() : end]))
    return blocks


def _has_role_data(snapshot: dict[str, Any]) -> bool:
    return any(
        role["pid"] is not None
        or role["frames"]
        or role["trap_number"] is not None
        or role["hot_rows"]
        for role in snapshot["roles"].values()
    )


def parse_trace_text(
    text: str,
    entry: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Parse kernel.rings.txt or slots.txt text into a structured report."""
    names, notes = _role_names(entry)
    blocks = _slot_blocks(text)
    parsed = [_parse_single_snapshot(block[2], names) for block in blocks]
    selected_index = len(parsed) - 1
    if len(blocks) > 1:
        for index in range(len(parsed) - 1, -1, -1):
            if _has_role_data(parsed[index]):
                selected_index = index
                break
    snapshot = parsed[selected_index]
    slot, slot_time, _ = blocks[selected_index]
    legacy_slots = slot is not None
    watchdog = _decode_watchdog(snapshot["watchdog"], entry, "slot")
    if watchdog is not None:
        watchdog["slot"] = slot
        watchdog["time"] = slot_time

    boot = snapshot["boot"]
    if isinstance(entry, dict):
        args = entry.get("kernel_args")
        if isinstance(args, list):
            args = " ".join(str(item) for item in args)
        if isinstance(args, str):
            boot["full"] = args
            boot["source"] = "entry.json"

    markers = snapshot["markers"]
    new_export = any(
        (
            markers["process_sample"],
            markers["user_stacks"],
            markers["user_hot"],
        )
    )
    warnings: list[str] = []
    if not new_export and not any(
        (
            markers["legacy_stacks_tag"],
            markers["legacy_hot_tag"],
            _has_role_data(snapshot),
            snapshot["hot_rows"],
            snapshot["processes"],
        )
    ):
        warnings.append(
            "legacy diagnostic file has no process sample, user stacks, or "
            "hot/trapped rows; rebuild the diagnostic image or inspect slots.txt"
        )
    warnings.extend(notes)
    if entry is None:
        warnings.append(
            "no entry.json metadata supplied; trace roles use default or "
            "boot-argument-derived names"
        )

    role_list = [
        {
            "slot": slot_index,
            "char": char,
            "name": names[slot_index],
        }
        for slot_index, char in enumerate(ROLE_CHARS)
    ]
    return {
        "schema": "peridot-trace-report/v1",
        "format": {
            "legacy_slots": legacy_slots,
            "new_trace_export": new_export,
            "snapshot_slot": slot,
            "snapshot_time": slot_time,
            "markers": markers,
        },
        "boot": boot,
        "autoreset": snapshot["autoreset"],
        "watchdog": watchdog,
        "trace_roles": role_list,
        "process_sample": snapshot["process_sample"],
        "processes": snapshot["processes"],
        "roles": snapshot["roles"],
        "hot_rows": snapshot["hot_rows"],
        "warnings": warnings,
    }


def _find_trace_file(path: Path) -> Path:
    if path.is_file():
        return path
    if not path.is_dir():
        raise FileNotFoundError(path)
    # Capture directories also contain the pre-boot baseline. Never select
    # that baseline as the post-boot trace just because it was copied later.
    if (path / "persistent").is_dir():
        path = path / "persistent"
    candidates = [
        path / "diag" / "files" / "kernel.rings.txt",
        path / "kernel.rings.txt",
        path / "slots.txt",
    ]
    candidates.extend(path.glob("persistent/*/diag/files/kernel.rings.txt"))
    candidates.extend(path.glob("*/diag/files/kernel.rings.txt"))
    candidates.extend(path.glob("**/diag/files/kernel.rings.txt"))
    candidates.extend(path.glob("**/slots.txt"))
    existing = {candidate for candidate in candidates if candidate.is_file()}
    if not existing:
        raise FileNotFoundError(
            f"no kernel.rings.txt or slots.txt under {path}"
        )
    # The decoder extracts an export after slots.txt, giving an older frozen
    # export a newer host mtime. Select a run first, then compare its recorded
    # uptime and slot numbers. Uptimes from different boots are incomparable.
    groups: dict[Path, list[Path]] = {}
    for candidate in existing:
        log_bin = _find_log_bin(candidate)
        run = log_bin.parent if log_bin else candidate.parent
        groups.setdefault(run, []).append(candidate)
    selected = max(groups.values(), key=lambda group: max(
        candidate.stat().st_mtime_ns for candidate in group))

    def snapshot_order(candidate: Path) -> tuple[float, int, int, str]:
        text = candidate.read_text(encoding="utf-8", errors="replace")
        recorded = [(float(time), int(slot)) for slot, time in re.findall(
            r"^#slot\s+(\d+)\s+t=(\d+(?:\.\d+)?)s(?:\s|$)", text, re.MULTILINE)]
        uptime, slot = max(recorded, default=(-1.0, -1))
        return uptime, slot, candidate.stat().st_mtime_ns, str(candidate)

    return max(selected, key=snapshot_order)


def _find_entry(source: Path) -> Path | None:
    parents = [source.parent, *source.parent.parents]
    for directory in parents[:12]:
        candidate = directory / "entry.json"
        if candidate.is_file():
            return candidate
    return None


def _find_log_bin(trace_file: Path) -> Path | None:
    directories = [trace_file.parent, *trace_file.parent.parents]
    for directory in directories[:6]:
        candidate = directory / "log.bin"
        if candidate.is_file():
            return candidate
    return None


def _extract_diagnostic_lines(path: Path) -> list[str]:
    """Keep high-value terminal markers from the raw persistent message buffer."""
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return []
    return [
        line
        for line in lines
        if any(marker in line for marker in DIAGNOSTIC_MARKERS)
    ]


def parse_launchd_boot_tasks(text: str) -> dict[str, Any]:
    """Keep observed task transitions without treating a missing finish as failure."""
    header = re.compile(
        r"\[System Event\]\s+\[(\d+)\]\s+\[([^]\r\n]+)\]\s+"
        r"\[Subsystem:\s*([^]\r\n]+)\]\s+\[Event:\s*([^]\r\n]+)\]\s*"
    )
    transitions = {
        'Doing boot task': 'started',
        'Finished boot task': 'finished',
        'Skipping boot-task': 'skipped',
        'optional boot task not present': 'optional-absent',
    }
    tasks: dict[str, Any] = {}
    for number, line in enumerate(text.splitlines(), 1):
        matches = list(header.finditer(line))
        for index, match in enumerate(matches):
            clock, level, subsystem, name = match.groups()
            if subsystem.strip() != 'launchd':
                continue
            end = matches[index + 1].start() if index + 1 < len(matches) else len(line)
            message = line[match.end():end].strip()
            # Messages may be followed by interleaved kernel output. Only
            # recognize exact prefixes emitted by launchd, retaining raw text.
            state = next((value for prefix, value in transitions.items()
                          if message == prefix or message.startswith(prefix + ' ')), None)
            if state is None and name not in tasks:
                continue
            task = tasks.setdefault(name, {'name': name, 'last_observation': None,
                                          'starts': 0, 'events': []})
            task['events'].append({'line': number, 'clock': clock, 'level': level,
                                   'message': message, 'transition': state})
            if state is not None:
                task['last_observation'] = state
                task['starts'] += int(state == 'started')
    return {'tasks': list(tasks.values()),
            'unfinished_observations': [name for name, task in tasks.items()
                                        if task['last_observation'] == 'started']}


def _read_watchdog_header(
    trace_file: Path,
    entry: dict[str, Any] | None,
) -> dict[str, Any] | None:
    """Decode the peridot extension appended to a v4 BootLog header."""
    path = _find_log_bin(trace_file)
    if path is None:
        return None
    with path.open("rb") as stream:
        blob = stream.read(4096)
    if len(blob) < WATCHDOG_HEADER_OFFSET + WATCHDOG_HEADER.size:
        return None
    magic, version, header_bytes = struct.unpack_from("<8sII", blob, 0)
    if (
        magic != b"SHLOG001"
        or version != 4
        or header_bytes < WATCHDOG_HEADER_OFFSET + WATCHDOG_HEADER.size
    ):
        return None
    values = WATCHDOG_HEADER.unpack_from(blob, WATCHDOG_HEADER_OFFSET)
    raw = dict(zip(WATCHDOG_HEADER_FIELDS, values))
    raw["raw"] = "header"
    watchdog = _decode_watchdog(raw, entry, "header")
    if watchdog is not None:
        watchdog.update(
            path=str(path),
            header_version=version,
            header_bytes=header_bytes,
            uptime_s=struct.unpack_from("<I", blob, 64)[0],
            round=struct.unpack_from("<I", blob, 68)[0],
            writer_state=struct.unpack_from("<I", blob, 84)[0],
        )
    return watchdog


def parse_report(
    source: Path,
    entry_path: Path | None = None,
) -> dict[str, Any]:
    trace_file = _find_trace_file(source)
    entry_file = entry_path or _find_entry(trace_file)
    entry = json.loads(entry_file.read_text(encoding="utf-8")) if entry_file else None
    report = parse_trace_text(trace_file.read_text(encoding="utf-8", errors="replace"), entry)
    header_watchdog = _read_watchdog_header(trace_file, entry)
    if header_watchdog is not None:
        report["watchdog_header"] = header_watchdog
    # A periodic snapshot can contain older progress rows. Read terminal
    # records from the same run's committed panic message buffer instead.
    if header_watchdog is not None and header_watchdog["writer_state"] == 5:
        path = Path(header_watchdog["path"]).with_name("msgbuf.txt")
        if path.is_file():
            message = path.read_text(encoding="utf-8", errors="replace")
            matches = list(re.finditer(r"^\[panic\] ", message, re.MULTILINE))
            tail = message[matches[-1].start():] if matches else ""
            if not tail and (rows := message.splitlines()) and rows[-1].startswith("[user-record] "):
                tail = rows[-1]
            if tail.strip():
                report["panic"] = {"source": str(path), "text": tail.strip()}
    log_bin = _find_log_bin(trace_file)
    if log_bin is not None:
        message_path = log_bin.with_name("msgbuf.txt")
        diagnostic_lines = _extract_diagnostic_lines(message_path)
        if diagnostic_lines:
            report["diagnostics"] = {
                "source": str(message_path),
                "lines": diagnostic_lines,
            }
        if message_path.is_file():
            tasks = parse_launchd_boot_tasks(
                message_path.read_text(encoding='utf-8', errors='replace'))
            if tasks['tasks']:
                report['launchd_boot_tasks'] = dict(tasks, source=str(message_path))
    report["source"] = str(trace_file)
    report["entry"] = str(entry_file) if entry_file else None
    return report


def _format_watchdog(watchdog: dict[str, Any]) -> list[str]:
    meta = [f"source={watchdog.get('source')}"]
    if watchdog.get("slot") is not None:
        meta.append(f"slot={watchdog['slot']}")
    if watchdog.get("time"):
        meta.append(f"time={watchdog['time']}")
    if watchdog.get("round") is not None:
        meta.append(f"round={watchdog['round']}")
    if watchdog.get("uptime_s") is not None:
        meta.append(f"uptime={watchdog['uptime_s']}s")
    if watchdog.get("writer_state") is not None:
        meta.append(f"writer_state={watchdog['writer_state']}")
    reset = watchdog.get("reset_reason", 0)
    reset_text = f"0x{reset:08x}"
    if watchdog.get("reset_reason_name"):
        reset_text += f"({watchdog['reset_reason_name']})"
    lines = [
        "watchdog ["
        + " ".join(meta)
        + "] "
        + f"present={int(watchdog.get('present', False))} "
        + f"stable={int(watchdog.get('stable', False))} "
        + f"flags=0x{watchdog.get('flags', 0):x} "
        + f"event=0x{watchdog.get('event_word', 0):08x} "
        + f"commit=0x{watchdog.get('commit_word', 0):08x} "
        + f"shown=0x{watchdog.get('shown_word', 0):08x} "
        + f"reset={reset_text} "
        + f"heartbeat=0x{watchdog.get('heartbeat', 0):08x} "
        + f"last=0x{watchdog.get('last_grid', 0):08x}"
    ]
    checkpoints = watchdog.get("commit_checkpoints") or []
    highest = watchdog.get("commit_highest_checkpoint")
    lines.append(
        "  checkpoints: "
        + (", ".join(checkpoints) if checkpoints else "(none)")
        + (f"; highest={highest}" if highest else "")
    )
    pending = watchdog.get("pending_checkpoints") or []
    if pending:
        lines.append("  pending uncommitted: " + ", ".join(pending))
    if watchdog.get("last_grid_highest_checkpoint"):
        lines.append(
            "  last reset grid: "
            + str(watchdog["last_grid_highest_checkpoint"])
        )
    lines.append(
        "  consistency: "
        + f"event_matches_commit={int(bool(watchdog.get('event_matches_commit')))} "
        + f"shown_matches_commit={int(bool(watchdog.get('shown_matches_commit')))} "
        + f"heartbeat_matches_commit={int(bool(watchdog.get('heartbeat_matches_commit')))} "
        + f"commit_tag=0x{watchdog.get('commit_tag_byte', 0):02x} "
        + f"commit_aux=0x{watchdog.get('commit_aux_byte', 0):02x}"
    )
    return lines


def format_report(report: dict[str, Any]) -> str:
    """Return a human-readable, deterministic summary of a parsed report."""
    lines: list[str] = []
    if report.get("source"):
        lines.append(f"source: {report['source']}")
    if report.get("entry"):
        lines.append(f"entry: {report['entry']}")
    fmt = report.get("format", {})
    if fmt:
        if fmt.get("new_trace_export"):
            format_name = "kernel.rings trace export"
        elif fmt.get("legacy_slots"):
            format_name = f"legacy slots snapshot {fmt.get('snapshot_slot')}"
        else:
            format_name = "legacy diagnostic file"
        lines.append(f"format: {format_name}")

    boot = report.get("boot", {})
    if boot.get("full"):
        lines.append(f"boot args: {boot['full']}")
    elif boot.get("length") is not None:
        lines.append(
            f"boot args: length={boot['length']} first32=[{boot.get('first32')}] "
            f"last32=[{boot.get('last32')}]"
        )
    if report.get("autoreset"):
        lines.append(f"autoreset: {report['autoreset'].get('raw', '')}")
    if panic := report.get("panic"):
        lines.extend([f"panic log: {panic['source']}", panic["text"]])
    if diagnostics := report.get("diagnostics"):
        lines.append(f"diagnostic markers: {diagnostics['source']}")
        lines.extend(diagnostics["lines"])
    if tasks := report.get('launchd_boot_tasks'):
        lines.append('launchd boot task observations from ' + tasks['source'])
        lines.append('Missing completion records do not establish a task failure')
        for task in tasks['tasks']:
            last = task['events'][-1]
            lines.append(f"  {task['name']} last={task['last_observation']} "
                         f"starts={task['starts']} line={last['line']} clock={last['clock']}")
    for field in ("watchdog", "watchdog_header"):
        watchdog = report.get(field)
        if watchdog:
            lines.extend(_format_watchdog(watchdog))

    roles = report.get("trace_roles", [])
    if roles:
        lines.append(
            "roles: " + " ".join(f"{item['char']}={item['name']}" for item in roles)
        )
    sample = report.get("process_sample")
    if sample:
        lines.append(
            "process sample: "
            + " ".join(f"{key}={value}" for key, value in sample.items())
        )
    for process in report.get("processes", []):
        lines.append(f"  PROC{process.get('slot')}: {process.get('text', process.get('raw', ''))}")

    for char in ROLE_CHARS:
        role = report.get("roles", {}).get(char)
        if not role:
            continue
        if not role.get("present") and not role.get("hot_rows"):
            lines.append(f"[{char}] {role.get('name')}: absent")
            continue
        role_line = (
            f"[{char}] {role.get('name')} pid={role.get('pid')} "
            f"cache+={role.get('cache_slide')} image={role.get('image')} "
            f"pc={role.get('pc')} lr={role.get('lr')}"
        )
        if role.get("last_observed"):
            role_line += " last_observed=true"
        lines.append(role_line)
        if role.get("trap_number") is not None:
            lines.append(
                f"  trap {role['trap_number']} ({role.get('trap_name')}) "
                + " ".join(
                    f"{key}={value}" for key, value in role.get("registers", {}).items()
                )
            )
        if role.get("frames"):
            frames = role["frames"]
            for offset in range(0, len(frames), 8):
                lines.append(f"  frames {offset + 1:02d}: {' '.join(frames[offset : offset + 8])}")
        if role.get("kernel_state") is not None:
            lines.append(
                "  kernel state "
                f"st={role.get('kernel_state')} hint={role.get('kernel_hint')} "
                f"pri={role.get('kernel_priority')} ev={role.get('kernel_event')}"
            )
        if role.get("kernel_frames"):
            frames = role["kernel_frames"]
            for offset in range(0, len(frames), 6):
                lines.append(f"  kernel frames {offset + 1:02d}: {' '.join(frames[offset : offset + 6])}")
        for group in role.get("thread_groups", []):
            prefix = f"  group #{group['index']}"
            if group.get("threads") is not None:
                prefix += (
                    f" x{group['threads']} peer=p{group['peer_pid']}"
                    f"({group.get('peer_name', '')}) pc={group.get('pc')}"
                    f" lr={group.get('lr')}"
                )
            if group.get("frames"):
                lines.append(f"{prefix} frames: {' '.join(group['frames'])}")
            else:
                lines.append(prefix)
        for row in role.get("other_rows", []):
            lines.append(f"  {row}")
        for row in role.get("hot_rows", []):
            lines.append(f"  {row.get('raw', row)}")

    unassigned = [
        row
        for row in report.get("hot_rows", [])
        if row.get("role") not in report.get("roles", {})
    ]
    for row in unassigned:
        lines.append(f"hot: {row.get('raw', row)}")
    if report.get("symbolication"):
        shared_cache = _load_shared_cache_module()
        lines.extend(shared_cache.format_symbolication_lines(report))
    for warning in report.get("warnings", []):
        lines.append(f"warning: {warning}")
    return "\n".join(lines)


def require_new_bootlog(before: Path, after: Path) -> None:
    try:
        baseline = json.loads((before / "pull.json").read_text(encoding="utf-8"))
        captured = json.loads((after / "pull.json").read_text(encoding="utf-8"))
        if any(baseline[key] != captured[key] for key in ("serial", "device", "layout")):
            raise ValueError("BootLog snapshots are from different devices or layouts")
        if baseline["window_sha256"] == captured["window_sha256"]:
            raise ValueError("BootLog window is unchanged from before the test")
        if baseline["header"]["boot_id"] == captured["header"]["boot_id"]:
            raise ValueError("BootLog header still reports the previous boot ID")
        if not captured["header"]["boot_id"] or captured["recovered_header"]:
            raise ValueError("BootLog has no independently verified new boot ID")
    except (OSError, KeyError, TypeError) as error:
        raise ValueError(f"BootLog attribution unavailable: {error}") from error


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "path",
        type=Path,
        help="kernel.rings.txt, slots.txt, diag directory, or capture directory",
    )
    parser.add_argument(
        "--entry",
        type=Path,
        help="entry.json with trace_roles metadata (auto-discovered by default)",
    )
    parser.add_argument(
        "--baseline",
        type=Path,
        help="require a new BootLog compared with this pre-boot pull directory",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="print the structured JSON report instead of the text summary",
    )
    parser.add_argument(
        "--symbolicate",
        action="store_true",
        help=(
            "annotate user addresses with an Apple dyld shared cache; "
            "implied by --cache-root"
        ),
    )
    parser.add_argument(
        "--cache-root",
        type=Path,
        help=(
            "directory containing dyld_shared_cache_<arch>; implies "
            "--symbolicate"
        ),
    )
    parser.add_argument(
        "--arch",
        default="arm64e",
        help="shared-cache architecture suffix (default: arm64e)",
    )
    args = parser.parse_args(argv)
    if args.baseline is not None:
        try:
            require_new_bootlog(args.baseline, args.path)
        except ValueError as error:
            print(f"BootLog excluded from this test: {error}", file=sys.stderr)
            return 2
    report = parse_report(args.path, args.entry)
    if args.symbolicate or args.cache_root is not None:
        shared_cache = _load_shared_cache_module()
        try:
            root = shared_cache.find_cache_root(args.cache_root, arch=args.arch)
            if root is None:
                raise shared_cache.SharedCacheError(
                    f"dyld_shared_cache_{args.arch} was not found in the known "
                    "APFS-FUSE mount locations; pass --cache-root"
                )
            with shared_cache.SharedCacheResolver.from_root(
                root,
                arch=args.arch,
            ) as resolver:
                report = shared_cache.annotate_report(report, resolver)
        except (OSError, shared_cache.SharedCacheError) as error:
            report = shared_cache.annotate_unavailable(report, str(error))
            report.setdefault("warnings", []).append(
                f"shared-cache symbolication unavailable: {error}"
            )
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=False))
    else:
        print(format_report(report))
    return 0


if __name__ == "__main__":
    sys.exit(main())
