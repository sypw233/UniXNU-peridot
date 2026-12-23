"""Decode the 4 x 8 peridot-caller.S grid in camera crops or full HD frames."""
import argparse
import bisect
import hashlib
import json
import struct
import sys
from collections import Counter
from pathlib import Path

import cv2
import numpy as np


TAGS = {1: 'unmapped LR', 2: 'panic LR', 3: 'exception PC', 4: 'unlock LR', 5: 'owned mutex caller LR'}
FATAL_TAGS = frozenset((6, 7, 8, 9, 10, 11, 12, 14))
USER_IMAGES = {
    'dyld': 'ab9887ed96c9c08ad68d4c6a5c27e8289fb0c9e55ec3e134547292a1ec579608',
    'launchd': 'c640246d38aaeb2d2372aff1e5aa0de59dec267f53c0dfc155f7837e717af68b',
}


def user_candidates(pc, instruction, directory):
    """Find candidates in pinned D17AP binaries. ASLR preserves the 4K offset."""
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'kits/XnuPrelink'))
    from kc_image import Image
    for name, digest in USER_IMAGES.items():
        path = directory / f'{name}-24A446.macho'
        if not path.is_file():
            continue
        data = path.read_bytes()
        if hashlib.sha256(data).hexdigest() != digest:
            continue
        image = Image(data)
        starts = sorted(image.function_starts())
        symbols = image.symbols()
        for section in image.sections:
            if section['name'] != '__text':
                continue
            start = section['va']
            for va in range(start + ((pc-start) & 4095), start + section['size'] - 3, 4096):
                if pc < va or image.read(va, 4) != instruction.to_bytes(4, 'little'):
                    continue
                index = bisect.bisect_right(starts, va) - 1
                label = ''
                if index >= 0 and (names := symbols.get(starts[index])):
                    label = f' {names[0]}+{va-starts[index]:#x}'
                yield f'Candidate {name} {va:#x}{label}, slide={pc-va:#x}'


def event_names(pc, table, *, heartbeat=False):
    if heartbeat:
        pc &= ~3
    if pc >> 24 != 0xfffffff0d5 or pc & 3:
        return None
    bits = (pc & 0xffffff) >> 2
    if not bits or bits >> len(table):
        return None
    return [table[str(i)] for i in range(len(table)) if bits & (1 << i)]


def combined_events(pc, table, *, heartbeat=False):
    if heartbeat:
        pc &= ~3
    if len(table) != 14:
        return None
    names = event_names(pc & ~0xff0000, table, heartbeat=heartbeat)
    if not names:
        return None
    payload = (pc >> 16) & 255
    if pc & 0xc000:
        names.append(f'last map/spawn errno (low byte)={payload}')
    elif pc & 0x2000:
        names.append(f'successful pread calls after ENOMEM >= {payload}')
    elif payload:
        return None
    return names


def exit_page(pc, *, critical_exit_pid_format=False):
    if pc & 3:
        return None
    kind = pc >> 28 & 15
    if kind in (8, 9):
        field, code = pc >> 20 & 255, pc >> 2 & 0x3ffff
        if kind == 8:
            return f'critical exit signal={field} status={code & 255}'
        return f'critical exit namespace={field} code(low 18 bits)={code:#x}'
    if kind in (6, 7):
        prefix = ''.join(chr((pc >> shift) & 127) for shift in (2, 9, 16))
        if critical_exit_pid_format:
            return f'critical exit pid(low 6 bits)={pc >> 23 & 63} prefix={prefix.rstrip(chr(0))!r}'
        return f'critical exit prefix={prefix!r}, fourth ASCII low 6 bits={pc >> 23 & 63:#x}'


def user_exception(votes):
    if votes.get(0xfffffff091c00414, 0) < 3:
        return None
    parts = []
    for tag in (10, 11, 12):
        matches = [word & 0xfffffff for word, count in votes.items()
                   if count >= 3 and word >> 28 == (0xfffffff00 | tag) and not word & 3]
        if len(matches) != 1:
            return None
        parts.append(matches[0])
    lo, op, hi = parts
    if hi >> 20:
        return None
    pc = lo | ((hi >> 2 & 0xfff) << 28)
    instruction = (op >> 2) | ((hi >> 14) << 26)
    return (pc, instruction) if pc and instruction else None


def indexed_record(votes):
    """Reassemble exactly one complete record. Never zero-fill lost pages."""
    fields = {}
    kinds = set()
    for word, count in votes.items():
        if count < 3 or word >> 28 != 0xfffffff0e or word & 3:
            continue
        index = (word >> 18) & 15
        value = (word >> 2) & 0xffff
        kind = ((word >> 22) ^ index ^ value ^ (value >> 6) ^ (value >> 12)) & 63
        if kind not in (1, 2, 3, 4, 5):
            continue
        kinds.add(kind)
        if fields.setdefault(index, value) != value:
            return None
    if len(fields) != 16 or len(kinds) != 1:
        return None
    raw = struct.pack('<16H', *(fields[i] for i in range(16)))
    return (kinds.pop(), *struct.unpack('<QQQII', raw))


def exit_pages(words, table, *, user_record=False, record_version=1,
               critical_exit_pid_format=False):
    # Require repeated frames to reject torn pages.
    votes = Counter(word for word in words if word is not None)
    if not any(count >= 3 and (word >> 28 & 15) in (8, 9) for word, count in votes.items()):
        return []
    pages = []
    for word, count in votes.most_common():
        if count < 3:
            continue
        label = exit_page(word, critical_exit_pid_format=critical_exit_pid_format)
        if not label and word & 0xc000:
            label = ', '.join(combined_events(word, table) or [])
        if label:
            pages.append(f'{word:#x}, {count} matching frames: {label}')
    if user_record and record_version == 1 and (record := user_exception(votes)):
        pc, instruction = record
        pages.append(f'EXC_ARM_PAC_FAIL user pc={pc:#x} instruction={instruction:#010x}')
    if user_record and record_version == 2:
        if record := indexed_record(votes):
            kind, pc, far, lr, esr, detail = record
            if kind == 1:
                pages.append(f'Last user abort pc={pc:#x} far={far:#x} lr={lr:#x} '
                             f'esr={esr:#010x} EC={esr >> 26:#x} code={detail:#x}')
            elif kind == 2:
                pages.append(f'Last EXC_ARM_PAC_FAIL pc={pc:#x} far={far:#x} lr={lr:#x} '
                             f'esr={esr:#010x} EC={esr >> 26:#x} instruction={detail:#x}')
            elif kind == 3:
                caller = 0xfffffff000000000 | esr
                pages.append(f'Last init SIGABRT via psignal pc={pc:#x} lr={far:#x} '
                             f'sp={lr:#x} kernel_caller={caller:#x} syscall_x16={detail:#x}')
            elif kind == 4:
                exception, code = esr & 0xff, esr >> 8
                pages.append(f'Last init SIGABRT via ux_handler pc={pc:#x} lr={far:#x} '
                             f'sp={lr:#x} exception={exception:#x} code={code:#x} '
                             f'subcode={detail:#x}')
            elif kind == 6:
                pages.append(f'Last init proc_prepareexit pc={pc:#x} lr={far:#x} '
                             f'sp={lr:#x} pid={esr:#x}')
            else:
                def short_text(word):
                    raw = struct.pack('<Q', word).split(b'\0', 1)[0]
                    return raw.decode('ascii', 'replace')
                reason = exit_page(0xfffffff000000000 | esr)
                pages.append(
                    f'Last critical exit pid={pc} prefix={short_text(far)!r} '
                    f'description={short_text(lr)!r} {reason or f"reason={esr:#x}"} '
                    f'wait_status={detail:#x} signal={detail & 0x7f} '
                    f'exit_status={(detail >> 8) & 0xff}'
                )
        elif any(word >> 28 == 0xfffffff0e for word in votes):
            pages.append('Incomplete or conflicting exception record')
    return pages


def fatal_display_report(words, table, *, user_record=False, record_version=1,
                         critical_exit_pid_format=False):
    """Report unique fatal pages and whether their record is known to be incomplete."""
    votes = Counter(word for word in words if word is not None)
    pages = exit_pages(words, table, user_record=user_record, record_version=record_version,
                       critical_exit_pid_format=critical_exit_pid_format)
    record = None
    if user_record and record_version == 1:
        record = user_exception(votes)
    elif user_record and record_version == 2:
        record = indexed_record(votes)
    record_pages_seen = any(
        count >= 3 and (word >> 28) & 15 in (10, 11, 12, 14)
        for word, count in votes.items()
    )
    incomplete = (
        any(page.startswith('Incomplete or conflicting') for page in pages)
        or bool(user_record and record is None and record_pages_seen)
    )
    if pages and record is not None and not incomplete:
        kind = 'PAC' if record_version == 1 else 'indexed user'
        pages.append(f'Complete {kind} exception record captured. '
                     'Repeated display pages are one cycle, not new faults.')
    return pages, record, incomplete


def nonfatal_frames(frames, words):
    """Keep progress frames so a partial fatal page cannot be mistaken for a stop."""
    return [frame for frame, word in zip(frames, words)
            if word is None or (word >> 28) & 15 not in FATAL_TAGS]


def syscall_result(pc, allowed=None, *, heartbeat=False):
    if heartbeat:
        pc &= ~3
    if pc >> 24 == 0xfffffff05a and not pc & 3:
        number = (pc >> 12) & 4095
        if allowed is None or number in allowed:
            return number, ((pc >> 2 & 1023) ^ 512) - 512


def exec_result(pc):
    if pc >> 18 == 0xfffffff00b400000 >> 18 and not pc & 3:
        return ((pc >> 2 & 0xffff) ^ 0x8000) - 0x8000


def init_reason(pc):
    if pc >> 22 != 0xfffffff00bc00000 >> 22 or pc & 3:
        return None
    return dict(namespace=(pc >> 16) & 63, code=(pc >> 2) & 8191,
                truncated=bool(pc & 0x8000))


def symbol_at(pc, metadata, path):
    layout = metadata.get('native_exec_layout')
    if not layout or not metadata.get('native_sha256') or not path.is_file():
        return None
    offset = pc - int(layout['new'], 16)
    if not 0 <= offset < int(layout['size'], 16):
        return None
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != metadata['native_sha256']:
        return None
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'kits/XnuPrelink'))
    from kc_image import Image
    image = Image(data)
    addr = int(layout['old'], 16) + offset
    starts = sorted(image.function_starts())
    index = bisect.bisect_right(starts, addr) - 1
    if index < 0 or index + 1 >= len(starts):
        return None
    start = starts[index]
    names = image.symbols().get(start)
    if names:
        return f"{names[0]}+{addr-start:#x} (native {addr:#x})"


def decode_full_frame(frame, *, tagged=False, syscall_grid=False, critical=False,
                      heartbeat=False):
    """Locate a unique pair of thin green rails in an uncropped HD frame."""
    if frame is None or frame.ndim != 3 or frame.shape[2] != 3:
        return None
    blue, green, red = cv2.split(frame.astype(np.int16))
    mask = ((green > 30) & (green-red > 12) & (green-blue > 5)).astype(np.uint8)
    _, labels, stats, _ = cv2.connectedComponentsWithStats(mask)
    rails = []
    for index, (_, _, width, height, area) in enumerate(stats[1:], 1):
        if width < 100 or width < 12 * height or area < 300:
            continue
        ys, xs = np.nonzero(labels == index)
        rails.append(np.array([np.median(ys), *np.percentile(xs, [1, 99])]))
    # Reject ambiguous scenes instead of choosing a convenient pair.
    if len(rails) != 2:
        return None
    upper, lower = sorted(rails, key=lambda rail: rail[0])
    widths = [rail[2]-rail[1] for rail in (upper, lower)]
    average_width = sum(widths) / 2
    if (min(widths) / max(widths) < .75
            or abs((upper[1]+upper[2])-(lower[1]+lower[2])) / 2 > .25 * average_width
            or not .7 < (lower[0]-upper[0]) / average_width < 1.3):
        return None
    values = []
    height, width = frame.shape[:2]
    for row in range(8):
        ratio = (104 + 144 * row) / 1216
        y, left, right = upper * (1-ratio) + lower * ratio
        y = round(y)
        for col in range(4):
            x = round(left + (col+.5) * (right-left) / 4)
            if not (2 <= x < width-2 and 1 <= y < height-1):
                return None
            values.append(np.median(frame[y-1:y+2, x-2:x+3], axis=(0, 1)).min())
    return decode_values(values, tagged, syscall_grid, critical, heartbeat=heartbeat)


def decode(frame, *, calibrated=False, tagged=False, compact=False,
           syscall_grid=False, critical=False, heartbeat=False, full_frame=False):
    """Find green horizontal rails, then sample the center of each cell."""
    if full_frame:
        return decode_full_frame(frame, tagged=tagged, syscall_grid=syscall_grid,
                                 critical=critical, heartbeat=heartbeat)
    if frame is None or min(frame.shape[:2]) < 64:
        return None
    blue, green, red = cv2.split(frame.astype(np.int16))
    # Keep the green-rail detector usable when the whole camera frame is
    # underexposed. White cells have no green excess, so lowering this bound
    # does not make them rails as long as the chroma checks remain in place.
    green_limit = 140
    if int(green.max()) < green_limit and int(green.max()) >= 40:
        green_limit = max(30, int(green.max() * .65))
    mask = (green > green_limit) & (green - red > 12) & (green - blue > 5)
    height, width = mask.shape
    if compact and (height, width) == (275, 234):
        # 1280 panel rows project to 132 camera pixels. Require both rails.
        if any(mask[y-6:y+7, 25:160].sum(axis=1).max() < 80 for y in (26, 152)):
            return None
        values = [np.median(frame[y-2:y+3, x-3:x+4], axis=(0, 1)).min()
                  for y in (37, 52, 67, 82, 97, 112, 127, 142)
                  for x in (44, 76, 108, 140)]
        return decode_values(values, tagged, syscall_grid, critical,
                             heartbeat=heartbeat)
    if (calibrated or compact) and (height, width) == (275, 202):
        # Full handset perspective warp. The compact grid fills the lower 47%.
        if all(mask[y-7:y+8, 15:187].sum(axis=1).max() >= 85 for y in (136, 260)):
            # Locate rail centers in the current image. The renderer places
            # cell centers 104+144*r rows below the upper rail center, with
            # 1216 rows between rail centers. Fixed camera coordinates drift
            # across the last rows and can turn dark cells into false bits.
            rails = []
            counts = mask.sum(axis=1)
            for lo, hi in ((127, 146), (248, 275)):
                peak = counts[lo:hi].max()
                if peak < 85:
                    return None
                hits = np.flatnonzero(counts[lo:hi] >= peak * .9) + lo
                left, right = np.percentile(np.nonzero(mask[hits])[1], [1, 99])
                if right - left < width * .6:
                    return None
                rails.append(((hits[0] + hits[-1]) / 2, left, right))
            values = []
            for row in range(8):
                ratio = (104 + 144 * row) / 1216
                y, left, right = np.array(rails[0]) * (1 - ratio) + np.array(rails[1]) * ratio
                y = round(y)
                for col in range(4):
                    x = round(left + (col + .5) * (right - left) / 4)
                    if not (2 <= x < width - 2 and 1 <= y < height - 1):
                        return None
                    values.append(np.median(frame[y-1:y+2, x-2:x+3], axis=(0, 1)).min())
            return decode_values(values, tagged, syscall_grid, critical,
                                 heartbeat=heartbeat)
        # The calibrated crop includes a large green halo below the bottom
        # rail. Use both rail positions, never the outer edge of the halo.
        if mask[8:36, 42:170].sum(axis=1).max() < 45 or mask[194:232, 25:155].sum(axis=1).max() < 45:
            return None
        values = []
        for row in range(8):
            for col in range(4):
                y = round(34 + 23.4 * row + .95 * col)
                x = round(58 - 1.9 * row + 31.6 * col)
                values.append(np.median(frame[y-3:y+4, x-3:x+4], axis=(0, 1)).min())
        return decode_values(values, tagged, syscall_grid, critical,
                             heartbeat=heartbeat)
    hits = np.flatnonzero(mask.sum(axis=1) > width * .35)
    if len(hits) < 4 or hits[-1] - hits[0] < height * .5:
        return None
    # Bloom and auto-exposure often wash out the center of a green rail.
    span = hits[-1] - hits[0]
    rails = []
    for edge in (hits[0], hits[-1]):
        ys = hits[abs(hits - edge) < .08 * span]
        if len(ys) < 2:
            return None
        xs = np.nonzero(mask[ys])[1]
        rails.append(np.percentile(xs, [1, 99]))
    gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
    values = []
    for row in range(8):
        ratio = (128 + (row + .5) * 304) / 2712
        y = round(hits[0] + ratio * span)
        left, right = rails[0] * (1 - ratio) + rails[1] * ratio
        for col in range(4):
            x = round(left + (col + .5) * (right - left) / 4)
            values.append(np.median(gray[y-2:y+3, x-2:x+3]))
    return decode_values(values, tagged, syscall_grid, critical,
                         heartbeat=heartbeat)


def decode_values(values, tagged, syscall_grid, critical=False, *, heartbeat=False):
    # Hot white cells saturate even when flare lifts nearby black cells.
    high = max(values)
    low_exposure = critical and high < 100
    minimum_range = 15 if low_exposure else (40 if critical else 70)
    if high < (20 if low_exposure else 150) or high - min(values) < minimum_range:
        return None
    pc = 0
    # The HD camera can underexpose the whole handset while preserving the
    # white/black cell separation. A fixed 150 floor discarded those frames.
    # Keep the stricter threshold for normal critical pages and use a bounded
    # relative threshold only for the low-exposure case.
    threshold = high * (.75 if low_exposure else (.94 if critical else .90))
    for value in values:
        # Bloom and perspective interpolation can lift a black cell close to
        # the white-cell level. Use a stable relative threshold.
        pc = (pc << 1) | int(value > threshold)
    if heartbeat:
        # v4 progress/syscall words carry a two-bit completion heartbeat in
        # bits 0..1.  Mask it only for callers that explicitly expect v4.
        pc &= ~3
    if pc & 3:
        return None
    if tagged and (pc >> 24 == 0xd5 or (syscall_grid and pc >> 24 == 0x5a)):
        return 0xfffffff000000000 | pc
    tag = pc >> 28
    if critical and tag in (6, 7, 8, 9, 10, 11, 12, 14):
        return 0xfffffff000000000 | pc
    if tag and (not tagged or tag not in TAGS):
        return None
    if tagged and exec_result(0xfffffff000000000 | pc) is not None:
        return 0xfffffff000000000 | pc
    if not 0x07000000 <= (pc & 0x0fffffff) < 0x0b000000 and not 0x0bc00000 <= pc < 0x0c000000:
        return None
    return 0xfffffff000000000 | pc


def consensus(frames):
    votes = Counter(pc for frame in frames if (pc := decode(frame)) is not None)
    if not votes:
        return None
    pc, count = votes.most_common(1)[0]
    if count >= 3 and count >= .8 * sum(votes.values()):
        return pc, count
    return None


def layout_status(pc):
    if pc >> 16 != 0xfffffff0086a or pc & 3:
        return None
    return dict(first_matches=bool(pc & 0x8000), last_matches=bool(pc & 0x4000),
                manifest=(pc >> 8) & 63, windows=(pc >> 2) & 63)


def ufs_status(pc):
    if pc >> 20 != 0xfffffff0087 or pc & 3:
        return None
    return dict(hc_read=(pc >> 19) & 1, enabled=(pc >> 18) & 1,
                hcs_low=(pc >> 10) & 255, major=(pc >> 6) & 15, minor=(pc >> 2) & 15)


def last_stable(frames, **options):
    """Progress can change on screen. Require a stable final run of decoded frames."""
    last, count = None, 0
    for frame in frames:
        pc = decode(frame, **options)
        if pc is None:
            continue
        count = count + 1 if pc == last else 1
        last = pc
    return (last, count) if count >= 3 else None


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path, help='one capture session with grid*.jpg')
    parser.add_argument('--full-frames', action='store_true',
                        help='decode full*.jpg using green rails, without fixed crop coordinates')
    args = parser.parse_args()
    entry = args.directory / 'entry.json'
    metadata = json.loads(entry.read_bytes()) if entry.is_file() else {}
    if args.full_frames and metadata.get('grid_version') not in (3, 4):
        parser.error('--full-frames requires renderer metadata with grid_version 3 or 4')
    pattern = 'full*.jpg' if args.full_frames else 'grid*.jpg'
    paths = sorted((p for p in args.directory.glob(pattern) if p.stem[4:].isdigit()),
                   key=lambda p: int(p.stem[4:]))
    frames = (cv2.imread(str(path)) for path in paths)
    version = metadata.get('grid_version')
    tagged = version in (2, 3, 4)
    heartbeat = version == 4
    partial = False
    if metadata.get('critical_exit_site'):
        frames = list(frames)
        words = [decode(frame, tagged=True, compact=True, critical=True,
                        heartbeat=heartbeat, full_frame=args.full_frames) for frame in frames]
        has_record = bool(metadata.get('user_exception_site') or metadata.get('user_abort_site'))
        record_version = metadata.get('user_record_version', 1)
        pages, record, incomplete = fatal_display_report(
            words, metadata['grid_events'], user_record=has_record, record_version=record_version,
            critical_exit_pid_format=metadata.get('critical_exit_pid_format', False))
        if pages:
            print('\n'.join(pages))
            if not incomplete:
                candidate = record if record_version == 1 else (
                    (record[1], record[-1]) if record and record[0] == 2 else None)
                candidates = (user_candidates(*candidate, Path(__file__).resolve().parents[1] / 'out')
                              if candidate else ())
                for candidate in candidates:
                    print(candidate)
                raise SystemExit(0)
            partial = True
        elif any(w and (w >> 28) & 15 in FATAL_TAGS for w in words):
            partial = True
        if partial:
            frames = nonfatal_frames(frames, words)
    result = (last_stable(frames, compact=version in (3, 4), critical=bool(metadata.get('critical_exit_site')),
                          syscall_grid=version == 3 and metadata.get('syscall_grid', False),
                          calibrated=bool(metadata.get('init_reason_site')) or tagged,
                          tagged=tagged, heartbeat=heartbeat, full_frame=args.full_frames)
              if metadata.get('progress_grid') or tagged else consensus(frames))
    if not result:
        raise SystemExit('Incomplete exit display; no reliable stable progress before it.'
                         if metadata.get('critical_exit_site') and partial else 'No reliable caller grid')
    pc, count = result
    if partial:
        print('Incomplete exit or exception display: no complete fatal record confirmed. '
              'Last stable progress before it (not a fault address):')
    if syscall := syscall_result(pc, metadata.get('syscall_filter')):
        print(f'Unix syscall {syscall[0]} returned errno {syscall[1]}, {count} matching frames')
        raise SystemExit(0)
    if pc >> 24 == 0xfffffff05a:
        raise SystemExit('Unexpected syscall outside image filter, possible torn grid')
    if pc >> 24 == 0xfffffff0d5:
        names = (combined_events(pc, metadata.get('grid_events', {}), heartbeat=True)
                 if version == 4 else event_names(pc, metadata.get('grid_events', {})))
        if not names:
            raise SystemExit('Unknown event bits or missing event table')
        print(f'Events {pc:#x}, {count} matching frames: {", ".join(names)}')
        raise SystemExit(0)
    tag = (pc >> 28) & 15
    pc &= ~0xf0000000
    sites = metadata.get('progress_sites', {})
    if tag:
        print(f'{TAGS[tag]} {pc:#x}, {count} matching frames')
    elif (error := exec_result(pc)) is not None:
        print(f'init __mac_execve returned {error} (signed low 16 bits), {count} matching frames')
    elif metadata.get('init_reason_site') and (reason := init_reason(pc)) is not None:
        print(f'initproc SIGKILL, {count} matching frames: {reason}')
    elif metadata.get('layout_grid') and (status := layout_status(pc)) is not None:
        print(f'UFS layout grid {pc:#x}, {count} matching frames: {status}')
    elif metadata.get('ufs_grid') and (status := ufs_status(pc)) is not None:
        print(f'UFS status grid {pc:#x}, {count} matching frames: {status}')
    elif hex(pc) in sites:
        print(f'Grid {pc:#x}, {count} matching frames. Last marker before {sites[hex(pc)]}.')
    else:
        print(f'Grid {pc:#x}, {count} matching frames. Check fault PC here or caller at {pc-4:#x}.')
    if not init_reason(pc):
        native = Path(__file__).resolve().parents[1] / 'out/current-native.macho'
        digest = metadata.get('native_sha256', '')
        paths = [native]
        if len(digest) == 64 and all(c in '0123456789abcdef' for c in digest):
            paths.append(native.parent / 'symbols' / f'{digest}.macho')
        for path in paths:
            if name := symbol_at(pc - 4 if tag in (1, 2, 4, 5) else pc, metadata, path):
                print(name)
                break
