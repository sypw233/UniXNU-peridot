#!/usr/bin/env python3
"""Helper to drive Stage 2 Peridot USB automation via an active capture directory's <out>/cmd queue."""
from __future__ import annotations

import argparse
import base64
from pathlib import Path
import time


def emit_cmd(out_dir: Path, lines: list[str]) -> None:
    cmd_path = out_dir / "cmd"
    tmp = out_dir / "cmd.tmp"
    # Wait briefly if the capture loop hasn't consumed the previous batch yet
    dl = time.monotonic() + 5.0
    while cmd_path.exists() and time.monotonic() < dl:
        time.sleep(0.05)
    tmp.write_text("\n".join(lines) + "\n", encoding="utf-8")
    tmp.replace(cmd_path)


def wait_consumed(out_dir: Path, timeout_s: float = 5.0) -> None:
    cmd_path = out_dir / "cmd"
    dl = time.monotonic() + timeout_s
    while cmd_path.exists() and time.monotonic() < dl:
        time.sleep(0.03)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, required=True)
    sub = ap.add_subparsers(dest="action", required=True)

    sub.add_parser("ping")
    sub.add_parser("snap")
    sub.add_parser("start")
    sub.add_parser("stop")
    sub.add_parser("release")
    sub.add_parser("fastboot")

    p_cfg = sub.add_parser("cfg")
    p_cfg.add_argument("height", type=int)
    p_cfg.add_argument("fps", type=int)

    p_tap = sub.add_parser("tap")
    p_tap.add_argument("x", type=int, help="0..65535")
    p_tap.add_argument("y", type=int, help="0..65535")
    p_tap.add_argument("--hold-ms", type=int, default=80)

    p_sw = sub.add_parser("swipe")
    p_sw.add_argument("x1", type=int)
    p_sw.add_argument("y1", type=int)
    p_sw.add_argument("x2", type=int)
    p_sw.add_argument("y2", type=int)
    p_sw.add_argument("--steps", type=int, default=12)
    p_sw.add_argument("--step-ms", type=int, default=25)

    p_btn = sub.add_parser("btn")
    p_btn.add_argument("key", choices=("home", "power", "volup", "voldown"))
    p_btn.add_argument("--hold-ms", type=int, default=100)

    p_raw = sub.add_parser("raw")
    p_raw.add_argument("line")

    p_stat = sub.add_parser("fstat")
    p_stat.add_argument("path")

    p_read = sub.add_parser("fread")
    p_read.add_argument("path")
    p_read.add_argument("off", type=int)
    p_read.add_argument("len", type=int)

    p_write = sub.add_parser("fwrite")
    p_write.add_argument("path")
    p_write.add_argument("text")

    args = ap.parse_args()
    out = args.out
    if args.action == "ping":
        emit_cmd(out, ["ping"])
    elif args.action == "snap":
        emit_cmd(out, ["screen.snap"])
    elif args.action == "start":
        emit_cmd(out, ["screen.start"])
    elif args.action == "stop":
        emit_cmd(out, ["screen.stop"])
    elif args.action == "release":
        emit_cmd(out, ["touch release"])
    elif args.action == "fastboot":
        emit_cmd(out, ["reboot.fastboot"])
    elif args.action == "cfg":
        emit_cmd(out, [f"screen.cfg {args.height} {args.fps}"])
    elif args.action == "tap":
        try:
            emit_cmd(out, [f"touch down {args.x} {args.y}"])
            wait_consumed(out)
            time.sleep(max(0.02, args.hold_ms / 1000.0))
        finally:
            emit_cmd(out, [f"touch up {args.x} {args.y}"])
    elif args.action == "swipe":
        try:
            emit_cmd(out, [f"touch down {args.x1} {args.y1}"])
            wait_consumed(out)
            time.sleep(0.03)
            for i in range(1, max(1, args.steps) + 1):
                t = i / max(1, args.steps)
                x = round(args.x1 + (args.x2 - args.x1) * t)
                y = round(args.y1 + (args.y2 - args.y1) * t)
                emit_cmd(out, [f"touch move {x} {y}"])
                wait_consumed(out)
                time.sleep(max(0.015, args.step_ms / 1000.0))
        finally:
            emit_cmd(out, [f"touch up {args.x2} {args.y2}"])
    elif args.action == "btn":
        try:
            emit_cmd(out, [f"btn {args.key} 1"])
            wait_consumed(out)
            time.sleep(max(0.03, args.hold_ms / 1000.0))
        finally:
            emit_cmd(out, [f"btn {args.key} 0"])
    elif args.action == "raw":
        emit_cmd(out, [args.line])
    elif args.action == "fstat":
        emit_cmd(out, [f"file.stat {args.path}"])
    elif args.action == "fread":
        emit_cmd(out, [f"file.read {args.path} {args.off} {args.len}"])
    elif args.action == "fwrite":
        data = args.text.encode("utf-8")
        off = 0
        first = True
        while off < len(data) or first:
            chunk = data[off : off + 512]
            b64 = base64.b64encode(chunk).decode("ascii")
            emit_cmd(out, [f"file.write {args.path} {off} {1 if first else 0} {b64}"])
            wait_consumed(out)
            off += len(chunk)
            first = False
            if not chunk:
                break
    wait_consumed(out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
