#!/usr/bin/env python3
"""Unified Windows host capture & control tool for Peridot SM8635 XNU CDC-ACM USB console.

Zero third-party dependencies (pure Python stdlib + Win32 ctypes + fastboot).
Features:
  - Auto-discovers Peridot CDC-ACM COM port via VID:1D6B PID:0104 (serial: peridot-p3)
  - Survives USB re-enumeration (closes stale handle, polls reappear, keeps appending)
  - Records structured timestamped lifecycle events in <out>/events.jsonl
  - Sideband command channel: drop bytes into <out>/send to transmit while capturing
  - Timed command injection via --send-at <sec>:<cmd> (repeatable)
  - On duration end / stop (unless --keep-running), sends [!] to reboot back to fastboot
    and verifies target serial via `fastboot -s <serial> getvar product`
  - Clean handle release in finally / SIGINT
"""
from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import subprocess
import sys
import time
import winreg

from peridot_usb_wire import PeridotBinaryDemux, save_screen_frame

# Win32 constants
GENERIC_READ = 0x80000000
GENERIC_WRITE = 0x40000000
OPEN_EXISTING = 3
INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
PURGE_TXABORT = 0x0001
PURGE_RXABORT = 0x0002
PURGE_TXCLEAR = 0x0004
PURGE_RXCLEAR = 0x0008
SETDTR = 5
SETRTS = 3
MAXDWORD = 0xFFFFFFFF

k32 = ctypes.WinDLL("kernel32", use_last_error=True)


class DCB(ctypes.Structure):
    _fields_ = [
        ("DCBlength", wintypes.DWORD),
        ("BaudRate", wintypes.DWORD),
        ("flags", wintypes.DWORD),
        ("wReserved", wintypes.WORD),
        ("XonLim", wintypes.WORD),
        ("XoffLim", wintypes.WORD),
        ("ByteSize", wintypes.BYTE),
        ("Parity", wintypes.BYTE),
        ("StopBits", wintypes.BYTE),
        ("XonChar", ctypes.c_char),
        ("XoffChar", ctypes.c_char),
        ("ErrorChar", ctypes.c_char),
        ("EofChar", ctypes.c_char),
        ("EvtChar", ctypes.c_char),
        ("wReserved1", wintypes.WORD),
    ]


class COMMTIMEOUTS(ctypes.Structure):
    _fields_ = [
        ("ReadIntervalTimeout", wintypes.DWORD),
        ("ReadTotalTimeoutMultiplier", wintypes.DWORD),
        ("ReadTotalTimeoutConstant", wintypes.DWORD),
        ("WriteTotalTimeoutMultiplier", wintypes.DWORD),
        ("WriteTotalTimeoutConstant", wintypes.DWORD),
    ]


class COMSTAT(ctypes.Structure):
    _fields_ = [
        ("flags", wintypes.DWORD),
        ("cbInQue", wintypes.DWORD),
        ("cbOutQue", wintypes.DWORD),
    ]


k32.CreateFileW.argtypes = [
    wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
    wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
]
k32.CreateFileW.restype = ctypes.c_void_p
k32.CloseHandle.argtypes = [ctypes.c_void_p]
k32.CloseHandle.restype = wintypes.BOOL
k32.SetupComm.argtypes = [ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD]
k32.SetupComm.restype = wintypes.BOOL
k32.GetCommState.argtypes = [ctypes.c_void_p, ctypes.POINTER(DCB)]
k32.GetCommState.restype = wintypes.BOOL
k32.SetCommState.argtypes = [ctypes.c_void_p, ctypes.POINTER(DCB)]
k32.SetCommState.restype = wintypes.BOOL
k32.SetCommTimeouts.argtypes = [ctypes.c_void_p, ctypes.POINTER(COMMTIMEOUTS)]
k32.SetCommTimeouts.restype = wintypes.BOOL
k32.EscapeCommFunction.argtypes = [ctypes.c_void_p, wintypes.DWORD]
k32.EscapeCommFunction.restype = wintypes.BOOL
k32.ClearCommError.argtypes = [ctypes.c_void_p, ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(COMSTAT)]
k32.ClearCommError.restype = wintypes.BOOL
k32.ReadFile.argtypes = [
    ctypes.c_void_p, ctypes.c_void_p, wintypes.DWORD,
    ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p,
]
k32.ReadFile.restype = wintypes.BOOL
k32.WriteFile.argtypes = [
    ctypes.c_void_p, ctypes.c_void_p, wintypes.DWORD,
    ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p,
]
k32.WriteFile.restype = wintypes.BOOL


class WinSerial:
    def __init__(self, port: str, baud: int = 115200, read_timeout_ms: int = 100):
        self.port = port
        dev = port if port.startswith("\\\\.\\") else f"\\\\.\\{port}"
        h = k32.CreateFileW(dev, GENERIC_READ | GENERIC_WRITE, 0, None, OPEN_EXISTING, 0, None)
        if h is None or h == INVALID_HANDLE_VALUE:
            err = ctypes.get_last_error()
            raise OSError(err, f"CreateFileW({port}) failed: WinError {err}")
        self.handle = h
        try:
            k32.SetupComm(self.handle, 262144, 65536)
            dcb = DCB()
            dcb.DCBlength = ctypes.sizeof(DCB)
            if k32.GetCommState(self.handle, ctypes.byref(dcb)):
                dcb.BaudRate = baud
                dcb.ByteSize = 8
                dcb.Parity = 0
                dcb.StopBits = 0
                # fBinary=1 (bit0), fDtrControl=ENABLE (bit4), fRtsControl=ENABLE (bit12)
                dcb.flags = (dcb.flags & ~((0x3 << 4) | (0x3 << 12))) | 1 | (1 << 4) | (1 << 12)
                k32.SetCommState(self.handle, ctypes.byref(dcb))
            k32.EscapeCommFunction(self.handle, SETDTR)
            k32.EscapeCommFunction(self.handle, SETRTS)
            to = COMMTIMEOUTS(
                ReadIntervalTimeout=MAXDWORD,
                ReadTotalTimeoutMultiplier=MAXDWORD,
                ReadTotalTimeoutConstant=read_timeout_ms,
                WriteTotalTimeoutMultiplier=0,
                WriteTotalTimeoutConstant=1500,
            )
            if not k32.SetCommTimeouts(self.handle, ctypes.byref(to)):
                err = ctypes.get_last_error()
                raise OSError(err, f"SetCommTimeouts({port}) failed: WinError {err}")
        except Exception:
            self.close()
            raise

    def read(self, max_bytes: int = 16384) -> bytes:
        if not self.handle:
            raise OSError(6, "Serial handle closed")
        buf = ctypes.create_string_buffer(max_bytes)
        got = wintypes.DWORD(0)
        ok = k32.ReadFile(self.handle, buf, max_bytes, ctypes.byref(got), None)
        if not ok:
            err = ctypes.get_last_error()
            raise OSError(err, f"ReadFile failed: WinError {err}")
        return buf.raw[:got.value]

    def write(self, data: bytes) -> int:
        if not self.handle:
            raise OSError(6, "Serial handle closed")
        if not data:
            return 0
        wrote = wintypes.DWORD(0)
        ok = k32.WriteFile(self.handle, data, len(data), ctypes.byref(wrote), None)
        if not ok:
            err = ctypes.get_last_error()
            raise OSError(err, f"WriteFile failed: WinError {err}")
        return wrote.value

    def clear_errors(self) -> int:
        if not self.handle:
            return 6
        errs = wintypes.DWORD(0)
        st = COMSTAT()
        if not k32.ClearCommError(self.handle, ctypes.byref(errs), ctypes.byref(st)):
            return ctypes.get_last_error()
        return 0

    def close(self) -> None:
        h = getattr(self, "handle", None)
        if h and h != INVALID_HANDLE_VALUE:
            k32.CloseHandle(h)
        self.handle = None


def active_serial_ports() -> set[str]:
    ports: set[str] = set()
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DEVICEMAP\SERIALCOMM") as k:
            i = 0
            while True:
                try:
                    _, val, _ = winreg.EnumValue(k, i)
                    if isinstance(val, str):
                        ports.add(val.strip().upper())
                    i += 1
                except OSError:
                    break
    except OSError:
        pass
    return ports


def discover_peridot_ports(vid: str = "1D6B", pid: str = "0104", serial_hint: str = "peridot-p3") -> list[tuple[str, str]]:
    """Return [(COMx, instance_id)] for currently active Peridot CDC-ACM interfaces."""
    live = active_serial_ports()
    if not live:
        return []
    found: list[tuple[str, str]] = []
    # Check both composite (MI_xx) and non-composite enum paths
    prefixes = [
        rf"SYSTEM\CurrentControlSet\Enum\USB\VID_{vid.upper()}&PID_{pid.upper()}",
        rf"SYSTEM\CurrentControlSet\Enum\USB\VID_{vid.upper()}&PID_{pid.upper()}&MI_00",
    ]
    for pfx in prefixes:
        try:
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, pfx) as base:
                i = 0
                while True:
                    try:
                        sub = winreg.EnumKey(base, i)
                        i += 1
                    except OSError:
                        break
                    if serial_hint and "MI_" not in pfx and serial_hint.lower() not in sub.lower():
                        # Still allow fallback if ParentIdPrefix matches later, so only filter strictly when multiple exist
                        pass
                    try:
                        with winreg.OpenKey(base, sub + r"\Device Parameters") as dp:
                            pname, _ = winreg.QueryValueEx(dp, "PortName")
                            if isinstance(pname, str) and pname.strip().upper() in live:
                                found.append((pname.strip().upper(), f"{pfx}\\{sub}"))
                    except OSError:
                        pass
        except OSError:
            pass
    # Deduplicate preserving order; prefer serial_hint match first
    seen = set()
    uniq = []
    for p, iid in found:
        if p in seen:
            continue
        seen.add(p)
        uniq.append((p, iid))
    uniq.sort(key=lambda item: (0 if (serial_hint and serial_hint.lower() in item[1].lower()) else 1, item[0]))
    return uniq


def fastboot_devices() -> dict[str, str]:
    try:
        res = subprocess.run(["fastboot", "devices"], capture_output=True, text=True, timeout=3)
    except Exception:
        return {}
    out: dict[str, str] = {}
    for line in (res.stdout + "\n" + res.stderr).splitlines():
        parts = line.strip().split()
        if len(parts) >= 2 and "fastboot" in parts[1].lower():
            out[parts[0]] = parts[1]
    return out


def verify_fastboot(device_serial: str | None, timeout_s: float, event) -> bool:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        fb = fastboot_devices()
        if fb and (device_serial is None or device_serial in fb):
            cmd = ["fastboot"]
            if device_serial:
                cmd += ["-s", device_serial]
            cmd += ["getvar", "product"]
            try:
                rem = max(0.5, min(3.0, deadline - time.monotonic()))
                r = subprocess.run(cmd, capture_output=True, text=True, timeout=rem)
                txt = (r.stdout + "\n" + r.stderr).strip()
                if r.returncode == 0 and "peridot" in txt.lower():
                    event("bootloader_verified", serial=device_serial or next(iter(fb)), output=txt.replace("\r", " ").replace("\n", " | "))
                    return True
            except subprocess.TimeoutExpired:
                pass
        time.sleep(0.25)
    event("bootloader_unverified", serial=device_serial, timeout_s=timeout_s)
    return False


def parse_send_at(specs: list[str]) -> list[tuple[float, bytes]]:
    out = []
    for s in specs:
        m = re.match(r"^(\d+(?:\.\d+)?):(.*)$", s, re.DOTALL)
        if not m:
            raise ValueError(f"Invalid --send-at spec: {s!r} (expected <sec>:<text>)")
        t = float(m.group(1))
        raw = m.group(2).encode("utf-8").decode("unicode_escape").encode("latin1")
        out.append((t, raw))
    out.sort(key=lambda x: x[0])
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--port", help="Explicit COM port (default: auto-discover VID:1D6B PID:0104)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--out", type=Path, required=True, help="Output directory for com3.bin, com3.txt, events.jsonl")
    ap.add_argument("--duration", type=float, default=180.0, help="Capture duration in seconds (0 = until fastboot/Ctrl-C)")
    ap.add_argument("--device-serial", default="cbaedb69", help="Expected fastboot device serial")
    ap.add_argument("--keep-running", action="store_true", help="Do not send [!] at end of capture")
    ap.add_argument("--bootloader-timeout", type=float, default=40.0, help="Seconds to wait for fastboot after [!]")
    ap.add_argument("--send-at", action="append", default=[], help="Send command at elapsed seconds, e.g. 90:U")
    ap.add_argument("--boot-image", type=Path, help="Optional: run `fastboot -s <serial> boot <img>` after starting")
    ap.add_argument("--stop-on-fastboot-after-data", action="store_true", default=True,
                    help="Stop capture cleanly if device returns to fastboot after streaming data")
    ap.add_argument("--no-stop-on-fastboot", dest="stop_on_fastboot_after_data", action="store_false")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    scheduled = parse_send_at(args.send_at)
    args.out.mkdir(parents=True, exist_ok=True)
    bin_path = args.out / "com3.bin"
    txt_path = args.out / "com3.txt"
    ev_path = args.out / "events.jsonl"
    send_path = args.out / "send"
    cmd_path = args.out / "cmd"
    files_dir = args.out / "files"
    demux = PeridotBinaryDemux()
    screens_saved = 0
    files_saved = 0

    t0 = time.monotonic()
    deadline = (t0 + args.duration) if args.duration > 0 else None
    ser: WinSerial | None = None
    total = 0
    connects = 0
    disconnects = 0
    last_fb_check = 0.0
    last_data_at = t0
    last_print_kb = 0
    boot_requested = False
    returned_to_fb = False

    with ev_path.open("a", encoding="utf-8") as ef, \
            bin_path.open("ab", buffering=0) as bf, \
            txt_path.open("a", encoding="utf-8", errors="replace", buffering=1) as tf:

        def event(kind: str, **fields) -> None:
            rec = {
                "time": datetime.now(timezone.utc).isoformat(),
                "elapsed": round(time.monotonic() - t0, 3),
                "event": kind,
                **fields,
            }
            ef.write(json.dumps(rec, ensure_ascii=False) + "\n")
            ef.flush()
            if not args.quiet:
                print(f"[{rec['elapsed']:7.2f}s] {kind} {fields}", flush=True)

        event("start", port=args.port or "auto", duration=args.duration, device_serial=args.device_serial,
              keep_running=args.keep_running, boot_image=str(args.boot_image) if args.boot_image else None)

        if args.boot_image and not boot_requested:
            boot_requested = True
            fb = fastboot_devices()
            if args.device_serial not in fb:
                event("boot_waiting_fastboot", serial=args.device_serial)
                fb_dl = time.monotonic() + 25.0
                while time.monotonic() < fb_dl and args.device_serial not in fastboot_devices():
                    time.sleep(0.3)
            cmd = ["fastboot", "-s", args.device_serial, "boot", str(args.boot_image)]
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=45)
            event("fastboot_boot", rc=r.returncode,
                  out=(r.stdout + " " + r.stderr).strip().replace("\r", " ").replace("\n", " | "))
            if r.returncode != 0:
                return 2

        try:
            while deadline is None or time.monotonic() < deadline:
                now = time.monotonic()
                elapsed = now - t0

                if ser is None:
                    # Check if device already returned to fastboot after we got data
                    if total > 0 and args.stop_on_fastboot_after_data and now - last_fb_check >= 1.0:
                        last_fb_check = now
                        fb = fastboot_devices()
                        if args.device_serial in fb:
                            event("fastboot_detected_while_disconnected", serial=args.device_serial, total=total)
                            returned_to_fb = True
                            break

                    candidates = [(args.port.upper(), "explicit")] if args.port else discover_peridot_ports()
                    if not candidates:
                        time.sleep(0.15)
                        continue
                    pname, iid = candidates[0]
                    try:
                        ser = WinSerial(pname, args.baud, read_timeout_ms=100)
                        connects += 1
                        event("connected", port=pname, instance=iid, connect_idx=connects, total=total)
                        last_data_at = time.monotonic()
                    except OSError as exc:
                        time.sleep(0.2)
                        continue

                # Dispatch scheduled --send-at commands once connected
                while scheduled and elapsed >= scheduled[0][0]:
                    t_due, payload = scheduled.pop(0)
                    try:
                        w = ser.write(payload)
                        event("send_at", due=t_due, payload=payload.decode("latin1"), written=w)
                    except OSError as exc:
                        event("send_error", payload=payload.decode("latin1"), err=str(exc))
                        ser.close()
                        ser = None
                        disconnects += 1
                        break
                if ser is None:
                    continue

                # Sideband <out>/send raw command file
                if send_path.exists():
                    try:
                        payload = send_path.read_bytes()
                        send_path.unlink(missing_ok=True)
                        if payload:
                            w = ser.write(payload)
                            event("sent", payload=payload.decode("utf-8", "replace"), written=w)
                    except OSError as exc:
                        event("send_error", source="file", err=str(exc))
                        ser.close()
                        ser = None
                        disconnects += 1
                        continue

                # Sideband <out>/cmd framed Stage 2 commands (one line per \x00P:<line>\n)
                if cmd_path.exists():
                    try:
                        lines = [ln.strip() for ln in cmd_path.read_text(encoding="utf-8", errors="replace").splitlines() if ln.strip()]
                        cmd_path.unlink(missing_ok=True)
                        for ln in lines:
                            pkt = b"\x00P:" + ln.encode("utf-8") + b"\n"
                            w = ser.write(pkt)
                            event("cmd_sent", cmd=ln, written=w)
                    except OSError as exc:
                        event("send_error", source="cmd", err=str(exc))
                        ser.close()
                        ser = None
                        disconnects += 1
                        continue

                # Read chunk (100ms timeout keeps loops responsive)
                try:
                    chunk = ser.read(16384)
                except OSError as exc:
                    disconnects += 1
                    event("disconnected", winerr=exc.errno, reason=str(exc), total=total, disconnects=disconnects)
                    ser.close()
                    ser = None
                    time.sleep(0.25)
                    continue

                if chunk:
                    bf.write(chunk)
                    text_bytes, frames, fchunks = demux.feed(chunk)
                    if text_bytes:
                        tf.write(text_bytes.decode("utf-8", errors="replace"))
                    for fr in frames:
                        saved = save_screen_frame(args.out, fr)
                        screens_saved += 1
                        event("screen_saved", frame_id=fr[0], snapshot=bool(fr[1]), width=fr[2], height=fr[3], path=str(saved))
                    for rid, flags, fbytes in fchunks:
                        files_dir.mkdir(parents=True, exist_ok=True)
                        fp = files_dir / f"pfl-{rid:08x}.bin"
                        fp.write_bytes(fbytes)
                        files_saved += 1
                        event("file_received", req_id=rid, flags=flags, bytes=len(fbytes), path=str(fp))
                    total += len(chunk)
                    last_data_at = time.monotonic()
                    kb = total // 65536
                    if kb > last_print_kb:
                        last_print_kb = kb
                        if not args.quiet:
                            print(f"[{time.monotonic()-t0:7.2f}s] rx total={total} B (screens={screens_saved} files={files_saved} wire_err={demux.errors})", flush=True)
                else:
                    # Periodically check port health when idle so vanished ports release fast
                    if time.monotonic() - last_data_at >= 2.0:
                        ce = ser.clear_errors()
                        if ce != 0:
                            disconnects += 1
                            event("disconnected_clearcomm", winerr=ce, total=total, disconnects=disconnects)
                            ser.close()
                            ser = None
                            time.sleep(0.25)

            # End of capture: return to fastboot unless --keep-running or already back
            fb_ok = returned_to_fb
            if not args.keep_running and not returned_to_fb:
                if ser is not None:
                    try:
                        w = ser.write(b"!")
                        event("bootloader_cmd_sent", cmd="!", written=w, total=total)
                    except OSError as exc:
                        event("bootloader_cmd_err", err=str(exc))
                    # Drain final acknowledgement bytes up to 3s until port drops
                    drain_dl = time.monotonic() + 3.0
                    while time.monotonic() < drain_dl:
                        try:
                            tail = ser.read(8192)
                            if tail:
                                bf.write(tail)
                                tf.write(tail.decode("utf-8", errors="replace"))
                                total += len(tail)
                        except OSError:
                            break
                    ser.close()
                    ser = None
                fb_ok = verify_fastboot(args.device_serial, args.bootloader_timeout, event)
            elif returned_to_fb:
                fb_ok = verify_fastboot(args.device_serial, args.bootloader_timeout, event)

            event("done", total=total, connects=connects, disconnects=disconnects,
                  screens=screens_saved, files=files_saved, wire_errors=demux.errors, fastboot_verified=fb_ok)
            return 0 if (args.keep_running or fb_ok) else 1
        except KeyboardInterrupt:
            event("interrupted", total=total, connects=connects, disconnects=disconnects)
            return 130
        finally:
            if ser is not None:
                ser.close()
                ser = None


if __name__ == "__main__":
    raise SystemExit(main())
