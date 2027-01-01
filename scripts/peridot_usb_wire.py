#!/usr/bin/env python3
"""Binary frame demux/encoder for Peridot Stage 2 CDC-ACM automation.

Supports two independent CRC32-protected binary frame types embedded cleanly
alongside normal UTF-8 console text without corrupting text logs:
  - GSC1 (\\x00GSC1\\r\\n\\x1a): RGB565_LE screen chunks / stop-resync control record
    (wire-compatible with UniXNU-OnePlus-Ace5 giulia_screen.h)
  - PFL1 (\\x00PFL1\\r\\n\\x1a): chunked file read/verify replies from persistent Data volume
"""
from __future__ import annotations

import binascii
from datetime import datetime, timezone
import json
from pathlib import Path
import struct
import zlib

GSC_MAGIC = b"\x00GSC1\r\n\x1a"
GSC_HEADER = struct.Struct("<8sIIHHIIIIII")  # 44 bytes LE
GSC_MAX_WIDTH = 1264
GSC_MAX_HEIGHT = 2780
GSC_MAX_BYTES = GSC_MAX_WIDTH * GSC_MAX_HEIGHT * 2
GSC_MAX_CHUNK = 1024

PFL_MAGIC = b"\x00PFL1\r\n\x1a"
PFL_HEADER = struct.Struct("<8sIIIIIII")  # 36 bytes LE: magic, id, flags, total, offset, size, crc, hcrc
PFL_MAX_BYTES = 1024 * 1024
PFL_MAX_CHUNK = 1024


def rgb565_to_png(width: int, height: int, pixels: bytes) -> bytes:
    if not (1 <= width <= GSC_MAX_WIDTH and 1 <= height <= GSC_MAX_HEIGHT and len(pixels) == width * height * 2):
        raise ValueError(f"Invalid RGB565 dimensions/size: {width}x{height} len={len(pixels)}")
    scanlines = bytearray()
    for y in range(height):
        scanlines.append(0)
        row = bytearray(width * 3)
        base = y * width * 2
        for x in range(width):
            i = base + x * 2
            px = pixels[i] | (pixels[i + 1] << 8)
            r = (px >> 11) & 31
            g = (px >> 5) & 63
            b = px & 31
            o = x * 3
            row[o] = (r << 3) | (r >> 2)
            row[o + 1] = (g << 2) | (g >> 4)
            row[o + 2] = (b << 3) | (b >> 2)
        scanlines.extend(row)

    def chunk(tag: bytes, payload: bytes) -> bytes:
        return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", binascii.crc32(tag + payload) & 0xFFFFFFFF)

    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(bytes(scanlines), 3))
        + chunk(b"IEND", b"")
    )


class PeridotBinaryDemux:
    """Separates GSC1 screen frames and PFL1 file replies from text console stream."""

    def __init__(self) -> None:
        self.pending = bytearray()
        self.quarantine = False
        self.errors = 0
        self.stops = 0
        # Screen reassembly
        self.s_id = None
        self.s_buf: bytearray | None = None
        # File reassembly
        self.f_id = None
        self.f_buf: bytearray | None = None

    def _next_magic(self) -> tuple[int, str | None]:
        ig = self.pending.find(GSC_MAGIC)
        ip = self.pending.find(PFL_MAGIC)
        if ig < 0 and ip < 0:
            return -1, None
        if ig >= 0 and (ip < 0 or ig < ip):
            return ig, "gsc"
        return ip, "pfl"

    def _partial_keep(self) -> int:
        keep = 0
        for marker in (GSC_MAGIC, PFL_MAGIC):
            for n in range(1, min(len(marker), len(self.pending) + 1)):
                if self.pending[-n:] == marker[:n]:
                    if n > keep:
                        keep = n
        return keep

    def feed(self, data: bytes) -> tuple[bytes, list[tuple], list[tuple]]:
        self.pending.extend(data)
        logs = bytearray()
        frames: list[tuple] = []
        files: list[tuple] = []

        while self.pending:
            at, kind = self._next_magic()
            if at < 0:
                keep = self._partial_keep()
                ready = len(self.pending) - keep
                if ready > 0 and not self.quarantine:
                    logs.extend(self.pending[:ready])
                del self.pending[:ready]
                break
            if at > 0:
                if not self.quarantine:
                    logs.extend(self.pending[:at])
                del self.pending[:at]

            if kind == "gsc":
                if len(self.pending) < GSC_HEADER.size:
                    break
                _, fid, flags, w, h, total, off, size, crc, fcrc, hcrc = GSC_HEADER.unpack_from(self.pending)
                ctrl = flags == 2 and not any((w, h, total, off, size, crc, fcrc))
                valid = (
                    fid != 0
                    and (
                        ctrl
                        or (
                            flags in (0, 1)
                            and 1 <= w <= GSC_MAX_WIDTH
                            and 1 <= h <= GSC_MAX_HEIGHT
                            and total == w * h * 2
                            and total <= GSC_MAX_BYTES
                            and 1 <= size <= GSC_MAX_CHUNK
                            and off <= total
                            and size <= total - off
                        )
                    )
                    and ((binascii.crc32(self.pending[8:40]) & 0xFFFFFFFF) == hcrc)
                )
                if not valid:
                    self.errors += 1
                    self.s_id = self.s_buf = None
                    self.quarantine = True
                    del self.pending[0]
                    continue
                if len(self.pending) < GSC_HEADER.size + size:
                    break
                payload = bytes(self.pending[GSC_HEADER.size : GSC_HEADER.size + size])
                del self.pending[: GSC_HEADER.size + size]
                self.quarantine = False
                if ctrl:
                    self.s_id = self.s_buf = None
                    self.stops += 1
                    continue
                if (binascii.crc32(payload) & 0xFFFFFFFF) != crc:
                    self.errors += 1
                    self.s_id = self.s_buf = None
                    self.quarantine = True
                    continue
                ident = (fid, flags, w, h, total, fcrc)
                if off == 0:
                    self.s_id, self.s_buf = ident, bytearray()
                if self.s_id != ident or self.s_buf is None or off != len(self.s_buf):
                    self.errors += 1
                    self.s_id = self.s_buf = None
                    continue
                self.s_buf.extend(payload)
                if len(self.s_buf) == total:
                    if (binascii.crc32(self.s_buf) & 0xFFFFFFFF) == fcrc:
                        frames.append((fid, flags, w, h, bytes(self.s_buf)))
                    else:
                        self.errors += 1
                    self.s_id = self.s_buf = None
            else:
                if len(self.pending) < PFL_HEADER.size:
                    break
                _, rid, flags, total, off, size, crc, hcrc = PFL_HEADER.unpack_from(self.pending)
                valid = (
                    rid != 0
                    and total <= PFL_MAX_BYTES
                    and ((total == 0 and off == 0 and size == 0) or (1 <= size <= PFL_MAX_CHUNK and off <= total and size <= total - off))
                    and ((binascii.crc32(self.pending[8:32]) & 0xFFFFFFFF) == hcrc)
                )
                if not valid:
                    self.errors += 1
                    self.f_id = self.f_buf = None
                    self.quarantine = True
                    del self.pending[0]
                    continue
                if len(self.pending) < PFL_HEADER.size + size:
                    break
                payload = bytes(self.pending[PFL_HEADER.size : PFL_HEADER.size + size])
                del self.pending[: PFL_HEADER.size + size]
                self.quarantine = False
                if size > 0 and (binascii.crc32(payload) & 0xFFFFFFFF) != crc:
                    self.errors += 1
                    self.f_id = self.f_buf = None
                    self.quarantine = True
                    continue
                ident = (rid, flags, total)
                if off == 0:
                    self.f_id, self.f_buf = ident, bytearray()
                if self.f_id != ident or self.f_buf is None or off != len(self.f_buf):
                    self.errors += 1
                    self.f_id = self.f_buf = None
                    continue
                self.f_buf.extend(payload)
                if len(self.f_buf) == total:
                    files.append((rid, flags, bytes(self.f_buf)))
                    self.f_id = self.f_buf = None

        return bytes(logs), frames, files


def save_screen_frame(out_dir: Path, frame: tuple) -> Path:
    fid, snapshot, w, h, pixels = frame
    sdir = out_dir / "screens"
    sdir.mkdir(parents=True, exist_ok=True)
    png = rgb565_to_png(w, h, pixels)
    latest = sdir / "latest.png"
    tmp = sdir / "latest.tmp"
    tmp.write_bytes(png)
    tmp.replace(latest)
    archived = sdir / f"screen-{fid:08x}.png"
    archived.write_bytes(png)
    meta = {
        "frame_id": fid,
        "snapshot": bool(snapshot),
        "width": w,
        "height": h,
        "bytes": len(pixels),
        "png_bytes": len(png),
        "received_utc": datetime.now(timezone.utc).isoformat(),
        "latest_png": str(latest.resolve()),
    }
    mt = sdir / "screen.json.tmp"
    mt.write_text(json.dumps(meta, indent=2), encoding="utf-8")
    mt.replace(sdir / "screen.json")
    return archived


def _selftest() -> None:
    demux = PeridotBinaryDemux()
    w, h = 4, 2
    pixels = struct.pack("<8H", 0xF800, 0x07E0, 0x001F, 0xFFFF, 0x0000, 0xFFE0, 0x07FF, 0xF81F)
    fcrc = binascii.crc32(pixels) & 0xFFFFFFFF
    body = struct.pack("<IIHHIIIIII", 1, 1, w, h, len(pixels), 0, len(pixels), fcrc, fcrc, 0)[:32]
    hcrc = binascii.crc32(body) & 0xFFFFFFFF
    pkt = GSC_MAGIC + body + struct.pack("<I", hcrc) + pixels
    stream = b"hello " + pkt[:17] + pkt[17:] + b" world"
    logs, frames, files = demux.feed(stream)
    assert logs == b"hello  world", logs
    assert len(frames) == 1 and frames[0][4] == pixels
    png = rgb565_to_png(w, h, pixels)
    assert png.startswith(b"\x89PNG\r\n\x1a\n")
    # PFL1 test
    fdata = b"unixnu-data-ok"
    pcrc = binascii.crc32(fdata) & 0xFFFFFFFF
    pbody = struct.pack("<IIIIII", 7, 1, len(fdata), 0, len(fdata), pcrc)
    phcrc = binascii.crc32(pbody) & 0xFFFFFFFF
    ppkt = PFL_MAGIC + pbody + struct.pack("<I", phcrc) + fdata
    logs2, _, files2 = demux.feed(b"A" + ppkt + b"B")
    assert logs2 == b"AB" and len(files2) == 1 and files2[0][2] == fdata
    print("WIRE_SELFTEST_OK", len(png))


if __name__ == "__main__":
    _selftest()
