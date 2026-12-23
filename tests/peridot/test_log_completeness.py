import importlib.util
from pathlib import Path
import struct


ROOT = Path(__file__).resolve().parents[2]


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


reader = load("read_sheng_log_for_completeness", ROOT / "scripts/read-sheng-log.py")
checker = load(
    "check_peridot_log_completeness",
    ROOT / "scripts/check-peridot-log-completeness.py",
)


def make_window(slot_lines):
    blocks = 128
    blob = bytearray(blocks * reader.BLOCK)
    tag = b"peridot-complete\0"
    header = reader.HEADER.pack(
        b"SHLOG001",
        4,
        reader.HEADER.size,
        0x1122,
        100,
        blocks,
        1,
        2,
        0,
        3,
        16,
        4,
        len(slot_lines),
        slot_lines[-1][0] if slot_lines else 0,
        1,
        0,
        0,
        0,
        2,
        tag.ljust(32, b"\0"),
    )
    blob[: len(header)] = header
    at = reader.HEADER.size
    blob[at : at + reader.EXPORT.size] = reader.EXPORT.pack(0, 0, 0, 0)
    at += reader.EXPORT.size
    blob[at : at + reader.EXPORT3.size] = reader.EXPORT3.pack(0)
    at += reader.EXPORT3.size
    blob[at : at + reader.DIAG4.size] = reader.DIAG4.pack(0, 0)
    for sequence, uptime in slot_lines:
        physical = sequence % 4
        line = f"#slot {sequence} t={uptime}s tag=peridot-complete\n".encode()
        start = (3 + physical * 16) * reader.BLOCK
        blob[start : start + len(line)] = line
    return bytes(blob)


def test_complete_contiguous_slots():
    report = checker.check_window(make_window([(0, 1), (1, 2), (2, 3)]))
    assert report["complete"] is True
    assert report["missing_sequences"] == []
    assert report["uptime_monotonic"] is True


def test_gap_is_reported():
    report = checker.check_window(make_window([(0, 1), (2, 3)]))
    assert report["complete"] is False
    assert report["missing_sequences"] == [1]
    assert report["reason"] == "slot sequence has gaps"
