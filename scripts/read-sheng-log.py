#!/usr/bin/env python3
"""Fetch the UniXNU diagnostic log (package/BootLog.c) from the sheng log reader (package/linux-log) over its USB CDC ACM shell and
decode it; then, unless --no-reboot, run /bin/rebootbl so the tablet returns to fastboot.

usage: read-sheng-log.py [--port /dev/cu.usbmodemXXXX] [--out build/sheng-logs] [--no-reboot] [--wait 120]
       read-sheng-log.py --decode log.bin [--out DIR]       (decode a saved window only)
       read-sheng-log.py --prev prev.bin [--out DIR]        (decode the previous run's copy: sysctl -b kern.unixnu_prev_log)
Output: DIR/<tag>-<boot id>/ log.bin, header.txt, msgbuf.txt, slots.txt (every slot of the run, oldest first), latest.txt,
heartbeat.txt and, for the phase extension, phase.txt; with a
header that names an export, also export.bin and export/ (the render server's pipeline-cache directory, files plus manifest.json). A version
3 export lies in the region below the log window and is fetched from the reader on its own; --decode reports it but cannot unpack it."""
import argparse
import base64
import glob
import gzip
import hashlib
import json
import os
import re
import select
import shlex
import struct
import sys
import time
import zlib
from pathlib import Path

try:
    import termios
    import tty
except ImportError:  # Windows can still use --decode on a saved window.
    termios = tty = None

ROOT = Path(__file__).resolve().parents[1]
BLOCK = 4096
HEADER = struct.Struct('<8sIIQQ8I6I32s')
FIELDS = ('magic', 'version', 'header_bytes', 'boot_id', 'first_lba', 'window_blocks', 'msg_first', 'msg_blocks', 'msg_bytes',
          'slot_first', 'slot_blocks', 'slot_count', 'slots_written', 'uptime_s', 'rounds', 'write_errors', 'gpt_open', 'gpt_last',
          'state', 'tag')
EXPORT = struct.Struct('<4I')   # version 2: export_first, export_blocks, export_bytes, export_generation
EXPORT_FIELDS = ('export_first', 'export_blocks', 'export_bytes', 'export_generation')
EXPORT3 = struct.Struct('<I')   # version 3: export_below (the export region ends that many blocks below the window)
DIAG4 = struct.Struct('<II')    # version 4: diag_first, diag_bytes (package/BootDiagExport.c, in the same region)
MSG5 = struct.Struct('<4I')     # version 5: msg_mode (0 linear, 1 stream ring), msg_resyncs, msg_head_lo, msg_head_hi
PHASE4 = struct.Struct('<4I')   # version 4 extension (header_bytes >= 164): phase, phase_round, phase_uptime, phase_errors
PHASE_NAMES = {
    0: 'idle',
    1: 'compose',
    2: 'slot_write',
    3: 'msg_copy',
    4: 'msg_write',
    5: 'header_write',
    6: 'sync',
    7: 'sleep',
    8: 'export',
    9: 'stopped',
}
HEARTBEAT_FIRST = 8177
HEARTBEAT_COUNT = 2
HEARTBEAT = struct.Struct('<8sIIQQ8I')
HEARTBEAT_FIELDS = (
    'magic', 'version', 'record_bytes', 'boot_id', 'seq',
    'round', 'phase', 'uptime_s', 'errors', 'io_status', 'stage',
    'flags', 'crc32',
)
HEARTBEAT_STAGE_NAMES = {
    0: 'idle',
    1: 'writer_ready',
    2: 'compose_begin',
    3: 'compose_done',
    4: 'slot_write_begin',
    5: 'slot_write_ok',
    6: 'slot_write_busy',
    7: 'slot_write_error',
    8: 'msg_copy_begin',
    9: 'msg_copy_done',
    10: 'msg_write_begin',
    11: 'msg_write_ok',
    12: 'msg_write_busy',
    13: 'msg_write_error',
    14: 'header_write_begin',
    15: 'header_write_ok',
    16: 'header_write_busy',
    17: 'header_write_error',
    18: 'sync_begin',
    19: 'sync_ok',
    20: 'sync_busy',
    21: 'sync_error',
    22: 'sync_skipped',
    23: 'sleep_begin',
    24: 'sleep_done',
    25: 'export_begin',
    26: 'stopped',
}
LOG_BLOCKS = 8192               # the window the reader dumps (package/linux-log/init, NativeUfs kLogReserveBlocks)
MSG_FIRST = 1
MSG_BLOCKS = 32
SLOT_FIRST = 33
SLOT_BLOCKS = 16


def unpack_export(blob, run, name='export'):
    """The export area's blob (package/BootLog.c, drivers/AdrenoMetal/CacheExport.h) into run/<name>/: the files and a manifest. The
    diagnostic export (name diag) has the same form with root /."""
    (run / f'{name}.bin').write_bytes(blob)
    raw_bytes, zbytes = struct.unpack_from('<II', blob, 8)
    if blob[:8] == b'SHEXP001':
        raw = zlib.decompress(blob[16:16 + zbytes])
    elif blob[:8] == b'SHEXR001':   # version 3: the stream as the plugin read it
        raw = blob[16:16 + raw_bytes]
    else:
        raise SystemExit('export holds no SHEXP001/SHEXR001 blob')
    if len(raw) != raw_bytes or raw[:8] != b'M2VCACH1':
        raise SystemExit('export blob is corrupt')
    at = 8
    (n,) = struct.unpack_from('<I', raw, at); at += 4
    root = raw[at:at + n].decode(); at += n
    (count,) = struct.unpack_from('<I', raw, at); at += 4
    out = run / name
    files = []
    for _ in range(count):
        plen, mode, uid, gid, size = struct.unpack_from('<IIIIQ', raw, at); at += 24
        rel = raw[at:at + plen].decode(); at += plen
        data = raw[at:at + size]; at += size
        if rel.startswith('/') or '..' in Path(rel).parts:
            raise SystemExit('export path escapes its directory: ' + rel)
        dest = out / 'files' / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(data)
        files.append(dict(path=rel, mode=mode, uid=uid, gid=gid, size=size, sha256=hashlib.sha256(data).hexdigest()))
    if at != len(raw):
        raise SystemExit('export blob has trailing bytes')
    (out / 'manifest.json').write_text(json.dumps(dict(directory=root, files=files, blob_sha256=hashlib.sha256(blob).hexdigest()), indent=1) + '\n')
    print(f'{out}: {count} files, {sum(f["size"] for f in files)} bytes from {root}')
    if (out / 'files/gpu.trace.bin').exists():
        import subprocess
        subprocess.run([sys.executable, str(Path(__file__).with_name('decode-gpu-trace.py')),
                        str(out / 'files'), '--out', str(out / 'gpu')], check=True)


    if (out/'files/kernel.latency.bin').exists():
        import subprocess
        command=[sys.executable,str(Path(__file__).with_name('decode-sheng-latency.py')),
                 str(out/'files/kernel.latency.bin'),'--out',str(out/'latency.jsonl')]
        for rel in ('private/var/tmp/NativeAdrenoMetal.trace/frames.trace',
                    'private/var/mobile/Library/Caches/com.apple.backboardd/m2v/frames.trace',
                    'private/var/root/Library/Caches/com.apple.backboardd/m2v/frames.trace'):
            frames=out/'files'/rel
            if frames.exists():command+=['--frames',str(frames)];break
        if (out/'files/kernel.touch.bin').exists():command+=['--touch',str(out/'files/kernel.touch.bin')]
        subprocess.run(command,check=True)



def header(blob):
    if len(blob) < BLOCK:
        raise SystemExit(f'log window too short ({len(blob)} bytes)')
    h = dict(zip(FIELDS, HEADER.unpack_from(blob)))
    if h['version'] >= 2:
        h.update(zip(EXPORT_FIELDS, EXPORT.unpack_from(blob, HEADER.size)))
    if h['version'] >= 3:
        (h['export_below'],) = EXPORT3.unpack_from(blob, HEADER.size + EXPORT.size)
    if h['version'] >= 4:
        diag_at = HEADER.size + EXPORT.size + EXPORT3.size
        h['diag_first'], h['diag_bytes'] = DIAG4.unpack_from(blob, diag_at)
        phase_at = diag_at + DIAG4.size
        if h['version'] == 4 and h['header_bytes'] >= phase_at + PHASE4.size:
            h['phase'], h['phase_round'], h['phase_uptime'], h['phase_errors'] = PHASE4.unpack_from(blob, phase_at)
    if h['version'] >= 5:
        h['msg_mode'], h['msg_resyncs'], low, high = MSG5.unpack_from(blob, HEADER.size + EXPORT.size + EXPORT3.size + DIAG4.size)
        h['msg_head'] = low | high << 32
    return h


def recover_header(blob):
    """Reconstruct the v4 commit header when data writes survived but block 0 did not.

    NativeUfs/BootLog append msgbuf to fixed blocks 1..32 and one text slot every 16
    blocks from block 33.  A reset while the header WRITE(10) is still in flight can
    leave those earlier commands on the medium while block 0 remains zero.  Recover
    only a contiguous slot chain ending at the newest timestamp so stale ring entries
    cannot be mistaken for the current run.
    """
    if len(blob) < BLOCK or len(blob) % BLOCK:
        return None
    window_blocks = len(blob) // BLOCK
    slot_count = (window_blocks - SLOT_FIRST) // SLOT_BLOCKS
    if slot_count <= 0:
        return None
    records = {}
    for physical in range(slot_count):
        at = (SLOT_FIRST + physical * SLOT_BLOCKS) * BLOCK
        record = blob[at:at + SLOT_BLOCKS * BLOCK].split(b'\0', 1)[0]
        match = re.match(
            rb'#slot ([0-9]+) t=([0-9]+)s tag=([^\r\n]*)\r?\n', record
        )
        if not match:
            continue
        number = int(match.group(1))
        uptime = int(match.group(2))
        tag = match.group(3)
        records[number] = (uptime, tag)
    if not records:
        return None

    newest = max(records, key=lambda number: (records[number][0], number))
    chain = {}
    expected_uptime = records[newest][0]
    number = newest
    while number in records:
        uptime, tag = records[number]
        if uptime > expected_uptime:
            break
        chain[number] = (uptime, tag)
        expected_uptime = uptime
        if number == 0:
            break
        number -= 1
    written = newest + 1
    first_needed = max(0, written - slot_count)
    if any(number not in chain for number in range(first_needed, written)):
        return None

    uptime, tag = chain[newest]
    # copy_msgbuf filters NUL bytes, so the first NUL is a reliable end marker
    # even when stale non-zero bytes remain later in the fixed 128 KiB area.
    message_area = blob[
        MSG_FIRST * BLOCK:(MSG_FIRST + MSG_BLOCKS) * BLOCK
    ].split(b'\0', 1)[0]
    boot_id = int.from_bytes(
        hashlib.sha256(blob).digest()[:8], 'little'
    ) & ((1 << 63) - 1)
    packed = HEADER.pack(
        b'SHLOG001', 4, 164, boot_id, 0, window_blocks,
        MSG_FIRST, MSG_BLOCKS, len(message_area),
        SLOT_FIRST, SLOT_BLOCKS, slot_count, written,
        uptime, written, 0, 0, 0, 6, tag[:32].ljust(32, b'\0'),
    )
    block = bytearray(BLOCK)
    block[:len(packed)] = packed
    at = HEADER.size
    block[at:at + EXPORT.size] = EXPORT.pack(0, 0, 0, 0)
    at += EXPORT.size
    block[at:at + EXPORT3.size] = EXPORT3.pack(0)
    at += EXPORT3.size
    block[at:at + DIAG4.size] = DIAG4.pack(0, 0)
    at += DIAG4.size
    block[at:at + PHASE4.size] = PHASE4.pack(0, written, uptime, 0)
    return bytes(block)


def messages(blob, h):
    """The kernel message buffer, oldest byte first. Version 5 in stream mode keeps a ring: the newest min(msg_head, area) bytes end
    at msg_head modulo the area. Every other header holds the linear form, msg_bytes long."""
    area = blob[h['msg_first'] * BLOCK:(h['msg_first'] + h['msg_blocks']) * BLOCK]
    if h.get('msg_mode') != 1:
        return area[:h['msg_bytes']]
    head, cap = h['msg_head'], len(area)
    if head <= cap:
        return area[:head]
    at = head % cap
    return area[at:] + area[:at]


def heartbeat(blob, boot_id=None):
    """Return the newest valid tail heartbeat record, or None.

    BootLog writes one 64-byte, CRC32-protected record to each of the two
    otherwise unused blocks 8177 and 8178.  A torn or partially persisted
    newest block therefore falls back to the other block.  When a real header
    is present, records from a previous boot are ignored by boot_id.  Headerless
    recovery has no trustworthy boot_id, so it chooses the greatest valid seq.
    """
    records = []
    for block in range(HEARTBEAT_FIRST, HEARTBEAT_FIRST + HEARTBEAT_COUNT):
        at = block * BLOCK
        if at + HEARTBEAT.size > len(blob):
            continue
        raw = blob[at:at + HEARTBEAT.size]
        fields = dict(zip(HEARTBEAT_FIELDS, HEARTBEAT.unpack(raw)))
        if fields['magic'] != b'SHBTLG01' or fields['version'] != 1:
            continue
        if fields['record_bytes'] != HEARTBEAT.size:
            continue
        if (zlib.crc32(raw[:HEARTBEAT.size - 4]) & 0xffffffff) != fields['crc32']:
            continue
        if boot_id is not None and fields['boot_id'] != boot_id:
            continue
        fields['magic'] = fields['magic'].split(b'\0', 1)[0].decode('ascii', 'replace')
        fields['block'] = block
        records.append(fields)
    return max(records, key=lambda record: record['seq']) if records else None


def heartbeat_text(record):
    """Stable key-value report for a tail heartbeat, including no-record case."""
    if record is None:
        return 'present=0\nsource=heartbeat\n'
    return (
        'present=1\n'
        'source=heartbeat\n'
        f'block={record["block"]}\n'
        f'boot_id={record["boot_id"]}\n'
        f'seq={record["seq"]}\n'
        f'round={record["round"]}\n'
        f'phase={record["phase"]}\n'
        f'phase_name={PHASE_NAMES.get(record["phase"], "unknown")}\n'
        f'stage={record["stage"]}\n'
        f'stage_name={HEARTBEAT_STAGE_NAMES.get(record["stage"], "unknown")}\n'
        f'uptime_s={record["uptime_s"]}\n'
        f'errors={record["errors"]}\n'
        f'io_status={record["io_status"]}\n'
        f'flags={record["flags"]}\n'
        f'crc32={record["crc32"]:08x}\n'
    )


PREV = struct.Struct('<8s4I')   # kern.unixnu_prev_log: magic, version, extent count, window blocks, reserved; then the extents


def prev_window(blob):
    """The window that kern.unixnu_prev_log (package/BootLog.c prev_log_copy) copied from: its extents back at their blocks, the rest
    zero, so that decode() reads it as the full window."""
    magic, version, extents, window_blocks, _ = PREV.unpack_from(blob, 0)
    if magic != b'SHPREV01' or version != 1:
        raise SystemExit(f'not a previous-run copy (magic {magic!r}, version {version})')
    table = struct.unpack_from(f'<{2 * extents}I', blob, PREV.size)
    window = bytearray(window_blocks * BLOCK)
    at = 4096
    for first, count in zip(table[0::2], table[1::2]):
        if first + count > window_blocks or at + count * BLOCK > len(blob):
            raise SystemExit('previous-run copy: an extent lies outside the window or the copy')
        window[first * BLOCK:(first + count) * BLOCK] = blob[at:at + count * BLOCK]
        at += count * BLOCK
    return bytes(window)


def decode(blob, out, expected_tag=None):
    original = blob
    h = header(blob)
    recovered = False
    real_header = h['magic'] == b'SHLOG001'
    if h['magic'] != b'SHLOG001':
        header_block = recover_header(blob)
        if header_block is None:
            raise SystemExit(
                f'no log header (magic {h["magic"]!r}) and no recoverable slot chain: '
                'nothing was written, or the window is not the log'
            )
        recovered = True
        blob = header_block + blob[BLOCK:]
        h = header(blob)
    # The recovered header synthesizes a boot_id from the blob; only a real
    # header can bind the tail heartbeat to this boot.
    beat = heartbeat(original if not real_header else blob,
                     h['boot_id'] if real_header else None)
    tag = h['tag'].split(b'\0')[0].decode(errors='replace') or 'untagged'
    run = out / f'{tag}-{h["boot_id"]:x}'
    run.mkdir(parents=True, exist_ok=True)
    (run / 'log.bin').write_bytes(blob)
    if recovered:
        (run / 'log-headerless.bin').write_bytes(original)
    lines = []
    for key, value in h.items():
        if isinstance(value, bytes):
            value = value.split(b'\0')[0].decode(errors='replace')
        elif isinstance(value, str):
            value = value.split('\0')[0]
        lines.append(f'{key}={value}')
    if recovered:
        lines.extend([
            'recovered_header=True',
            'recovered_state=6',
            'recovered_headerless_sha256=' + hashlib.sha256(original).hexdigest(),
        ])
    (run / 'header.txt').write_text('\n'.join(lines) + '\n')
    (run / 'heartbeat.txt').write_text(heartbeat_text(beat))
    if 'phase' in h:
        phase_text = (
            f'source=header\nphase={h["phase"]}\n'
            f'phase_name={PHASE_NAMES.get(h["phase"], "unknown")}\n'
            f'round={h["phase_round"]}\nuptime_s={h["phase_uptime"]}\n'
            f'errors={h["phase_errors"]}\n'
            f'heartbeat_present={int(beat is not None)}\n'
            f'heartbeat_seq={beat["seq"] if beat else 0}\n'
            f'heartbeat_stage={beat["stage"] if beat else 0}\n'
            f'heartbeat_stage_name={HEARTBEAT_STAGE_NAMES.get(beat["stage"], "unknown") if beat else "none"}\n'
            f'heartbeat_uptime_s={beat["uptime_s"] if beat else 0}\n'
            f'heartbeat_io_status={beat["io_status"] if beat else 0}\n'
        )
        (run / 'phase.txt').write_text(phase_text)
    records = []
    first_checkpoint = h['slot_first'] + h['slot_count'] * h['slot_blocks']
    for block in range(first_checkpoint, min(h['window_blocks'], len(blob) // BLOCK)):
        record = blob[block * BLOCK:(block + 1) * BLOCK].split(b'\0', 1)[0]
        if record.startswith(b'SHSTG001\n'):
            fields = dict(line.split('=', 1) for line in record.decode(errors='replace').splitlines() if '=' in line)
            if fields.get('tag') == (expected_tag or tag):
                records.append((int(fields.get('sequence', 0)), record))
    if records:
        records.sort(key=lambda item: item[0])
        (run / 'startup-checkpoints.txt').write_bytes(b'\n\n'.join(record for _, record in records) + b'\n')
        checkpoint = records[-1][1]
        (run / 'startup-checkpoint.txt').write_bytes(checkpoint + b'\n')
        print(checkpoint.decode(errors='replace'))
    msg = messages(blob, h)
    (run / 'msgbuf.txt').write_bytes(msg)
    count, written = h['slot_count'], h['slots_written']
    first = max(0, written - count)
    slots = []
    for n in range(first, written):
        at = (h['slot_first'] + (n % count) * h['slot_blocks']) * BLOCK
        slots.append(blob[at:at + h['slot_blocks'] * BLOCK].split(b'\0')[0].decode(errors='replace'))
    (run / 'slots.txt').write_text('\n'.join(slots))
    (run / 'latest.txt').write_text(slots[-1] if slots else '')
    if h.get('export_bytes') and not h.get('export_below'):
        start = h['export_first'] * BLOCK
        unpack_export(blob[start:start + h['export_bytes']], run)
    elif h.get('export_bytes'):
        print(f'export generation {h["export_generation"]}: {h["export_bytes"]} bytes below the window (fetched separately)')
    recovery = ' recovered-header' if recovered else ''
    if beat is None:
        beat_summary = 'heartbeat=none'
    else:
        beat_summary = (
            f'heartbeat=seq:{beat["seq"]} stage:{HEARTBEAT_STAGE_NAMES.get(beat["stage"], "unknown")} '
            f'round:{beat["round"]} phase:{PHASE_NAMES.get(beat["phase"], "unknown")} '
            f'uptime:{beat["uptime_s"]}s io:{beat["io_status"]} errors:{beat["errors"]} '
            f'block:{beat["block"]}'
        )
    print(f'{run}: tag={tag}{recovery} uptime={h["uptime_s"]}s slots={written} (kept {len(slots)}) rounds={h["rounds"]} '
          f'errors={h["write_errors"]} gpt={h["gpt_open"]:x}/{h["gpt_last"]:x} msgbuf={len(msg)} bytes {beat_summary}')
    return run


class Port:
    def __init__(self, path, deadline=None):
        if termios is None or tty is None:
            raise SystemExit('USB CDC fetch is unavailable on this host; use --decode')
        self.deadline = deadline
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY)
        tty.setraw(self.fd)
        attrs = termios.tcgetattr(self.fd)
        attrs[2] |= termios.CLOCAL | termios.CREAD
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)

    def close(self):
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None

    def send(self, text):
        os.write(self.fd, text.encode())

    def read_until(self, marker, timeout):
        data, end = bytearray(), time.monotonic() + timeout
        if self.deadline is not None:
            end = min(end, self.deadline)
        while marker not in data:
            if time.monotonic() > end:
                raise SystemExit(f'timed out waiting for {marker!r}; last output: {bytes(data[-300:])!r}')
            ready, _, _ = select.select([self.fd], [], [], 0.5)
            if ready:
                chunk = os.read(self.fd, 1 << 16)
                if not chunk:
                    raise SystemExit('serial port closed')
                data += chunk
        return bytes(data)


def find_port(wait):
    end = time.time() + wait
    while time.time() < end:
        ports = sorted(glob.glob('/dev/cu.usbmodem*'))
        if ports:
            return ports[0]
        time.sleep(1)
    raise SystemExit('no /dev/cu.usbmodem* port: is the log reader booted?')


class Shell:
    def __init__(self, port_path, deadline=None):
        self.port = Port(port_path, deadline)
        try:
            time.sleep(0.5)
            self.port.send('\n')
            time.sleep(0.5)
            self.port.send('stty -echo 2>/dev/null; echo R$((40+2))R\n')
            self.port.read_until(b'R42R', 30)
        except BaseException:
            self.close()
            raise

    def close(self):
        self.port.close()

    # The markers are computed by the shell, so the echoed command (if echo is still on) never contains them. '@' is not a base64 character.
    def run(self, command, timeout=120):
        self.port.send('echo @@B$((40+2))@@; ' + command + '; echo @@E$((40+2))@@\n')
        data = self.port.read_until(b'@@E42@@', timeout)
        return data[data.rindex(b'@@B42@@') + 7:data.rindex(b'@@E42@@')].strip()

    # Transfer one gzip in 64 KiB pieces, each retried separately after checking its MD5.
    def pull(self, path, timeout=120, retries=6):
        path = shlex.quote(path)
        summary = self.run(f'gzip -c {path} > /run/l.gz; wc -c < /run/l.gz; md5sum /run/l.gz', timeout).split()
        total, want = int(summary[0]), summary[1].decode()
        piece, data = 65536, bytearray()
        for n in range((total + piece - 1) // piece):
            for attempt in range(retries):
                body = self.run(f'dd if=/run/l.gz bs={piece} skip={n} count=1 2>/dev/null | md5sum; dd if=/run/l.gz bs={piece} skip={n} count=1 2>/dev/null | base64', 60)
                first, _, rest = body.partition(b'\n')
                try:
                    chunk = base64.b64decode(re.sub(rb'[^A-Za-z0-9+/=]', b'', rest))
                except Exception:
                    chunk = b''
                if first.split() and hashlib.md5(chunk).hexdigest() == first.split()[0].decode():
                    break
                print(f'piece {n} corrupt; retrying', file=sys.stderr)
            else:
                raise SystemExit(f'piece {n} failed {retries} times')
            data += chunk
        if len(data) != total or hashlib.md5(data).hexdigest() != want:
            raise SystemExit('transfer does not match the reader\'s MD5')
        return bytes(data)


def fetch(port_path, out, reboot, retries=6, expected_tag=None):
    shell = Shell(port_path)
    run = shell.run
    def pull(path, timeout=120):
        return shell.pull(path, timeout, retries)

    data = pull('/run/log.bin')
    (out / 'last-raw.gz').parent.mkdir(parents=True, exist_ok=True)
    (out / 'last-raw.gz').write_bytes(data)
    window = gzip.decompress(data)
    run_dir = decode(window, out, expected_tag)
    h = header(window)
    if expected_tag and h['tag'].split(b'\0', 1)[0].decode(errors='replace') != expected_tag:
        h['export_bytes'] = h['diag_bytes'] = 0
    # The export region below the window, read from userdata on the reader (the same partition lookup as its init).
    def region(first, size, name):
        blocks = (size + BLOCK - 1) // BLOCK
        made = run('P=; for u in /sys/class/block/*/uevent; do grep -q "^PARTNAME=userdata$" "$u" && P=$(basename $(dirname "$u")); done; '
                   'B=$(( $(cat /sys/class/block/$P/size) / 8 )); '
                   f'dd if=/dev/$P of=/run/{name}.bin bs=4096 skip=$((B - {LOG_BLOCKS} - {h["export_below"]} + {first})) '
                   f'count={blocks} 2>/dev/null; wc -c < /run/{name}.bin', 300)
        if int(made.split()[-1]) != blocks * BLOCK:
            raise SystemExit(f'{name} region read short: {made!r}')
        unpack_export(gzip.decompress(pull(f'/run/{name}.bin', 1800))[:size], run_dir, name)
        run(f'rm -f /run/{name}.bin /run/l.gz')

    # A region that fails to unpack still sends the tablet back to fastboot; the error is raised after.
    try:
        if h.get('export_bytes') and h.get('export_below'):
            region(h['export_first'], h['export_bytes'], 'export')
        if h.get('diag_bytes') and h.get('export_below'):
            region(h['diag_first'], h['diag_bytes'], 'diag')
    finally:
        try:
            if reboot:
                shell.port.send('/bin/rebootbl\n')
                print('sent rebootbl: the tablet should come back in fastboot')
        finally:
            shell.close()
    return run_dir


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port')
    ap.add_argument('--out', type=Path, default=ROOT / 'build/sheng-logs')
    ap.add_argument('--no-reboot', action='store_true')
    ap.add_argument('--wait', type=int, default=120)
    ap.add_argument('--decode', type=Path)
    ap.add_argument('--prev', type=Path, help="kern.unixnu_prev_log output: the previous run's log, copied by the next run")
    ap.add_argument('--expected-tag')
    a = ap.parse_args()
    if a.decode:
        decode(a.decode.read_bytes(), a.out, a.expected_tag)
        return
    if a.prev:
        decode(prev_window(a.prev.read_bytes()), a.out, a.expected_tag)
        return
    fetch(a.port or find_port(a.wait), a.out, not a.no_reboot, expected_tag=a.expected_tag)


if __name__ == '__main__':
    main()
