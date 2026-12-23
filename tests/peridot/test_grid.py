from pathlib import Path
import sys
import unittest
import struct
from collections import Counter

import cv2
import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
from peridot_grid import (combined_events, consensus, decode, decode_full_frame, decode_values, event_names,
                          exec_result, exit_page, exit_pages, fatal_display_report,
                          indexed_record, init_reason, last_stable, layout_status,
                          nonfatal_frames, syscall_result, ufs_status)


def frame(pc):
    image = np.zeros((224, 182, 3), np.uint8)
    image[30:38, 36:144] = image[190:200, 36:144] = (40, 220, 40)
    for bit in range(32):
        y = 38 + (bit // 4) * 19
        x = 36 + (bit % 4) * 27
        if (pc >> (31 - bit)) & 1:
            image[y:y+19, x:x+27] = 225
    return cv2.GaussianBlur(image, (5, 5), 1)


class GridTest(unittest.TestCase):
    @staticmethod
    def full_frame(word, *, dx=0, dy=0, brightness=225):
        image = np.zeros((720, 1280, 3), np.uint8)
        # A thick boot colour bar must not be mistaken for a diagnostic rail.
        image[70:96, 500:690] = (2, 62, 1)
        for y in (280+dy, 472+dy):
            image[y-5:y+6, 490+dx:685+dx] = (2, 62, 1)
        for bit in range(32):
            row, col = divmod(bit, 4)
            y = round(280+dy + (104+144*row)*192/1216)
            x = round(490+dx + (col+.5)*194/4)
            if word >> (31-bit) & 1:
                image[y-2:y+3, x-4:x+5] = brightness
        return image

    def test_full_frame_rails(self):
        for dx, dy, brightness in ((0, 0, 225), (-270, 100, 34), (240, -120, 225)):
            with self.subTest(dx=dx, dy=dy, brightness=brightness):
                image = self.full_frame(0x90200018, dx=dx, dy=dy, brightness=brightness)
                self.assertEqual(decode(image, full_frame=True, tagged=True, critical=True),
                                 0xfffffff090200018)

    def test_full_frame_rejects_missing_or_ambiguous_rails(self):
        image = self.full_frame(0x90200018)
        image[460:485] = 0
        self.assertIsNone(decode_full_frame(image, tagged=True, critical=True))
        image = self.full_frame(0x90200018)
        image[590:601, 490:685] = (2, 62, 1)
        self.assertIsNone(decode_full_frame(image, tagged=True, critical=True))
        self.assertIsNone(decode_full_frame(np.zeros((720, 1280, 3), np.uint8)))
        self.assertIsNone(decode_full_frame(None))

    def test_full_frame_rejects_misalignment_and_wrong_spacing(self):
        for lower_y, lower_x in ((472, 800), (600, 490)):
            image = self.full_frame(0x90200018)
            image[460:485] = 0
            image[lower_y-5:lower_y+6, lower_x:lower_x+195] = (2, 62, 1)
            self.assertIsNone(decode_full_frame(image, tagged=True, critical=True))

    def test_hd_uses_current_renderer_geometry(self):
        # Narrow white centers expose sampling drift hidden by oversized
        # synthetic cells. Coordinates follow peridot-caller.S directly.
        for word in (0x19fb1a30, 0xd500000c, 0x9020002c):
            with self.subTest(word=word):
                image = np.zeros((275, 202, 3), np.uint8)
                image[134:141, 2:199] = image[258:265, 2:199] = (40, 220, 40)
                for bit in range(32):
                    row, col = divmod(bit, 4)
                    y = round(137 + (104 + 144 * row) * 124 / 1216)
                    x = round(2 + (col + .5) * 196 / 4)
                    if word >> (31 - bit) & 1:
                        image[y-2:y+3, x-4:x+5] = 230
                self.assertEqual(decode(image, compact=True, tagged=True, critical=True),
                                 0xfffffff000000000 | word)
                image[255:] = 0
                self.assertIsNone(decode(image, compact=True, tagged=True, critical=True))
        self.assertIsNone(decode(np.zeros((275, 202, 3), np.uint8), compact=True))

    def test_low_exposure_critical_grid(self):
        values = [0, 0, 0, 29, 32, 0, 0, 29, 30, 27, 28, 26, 28, 0, 27, 26,
                  0, 0, 0, 26, 26, 0, 26, 0, 0, 0, 27, 27, 0, 0, 0, 0]
        self.assertEqual(decode_values(values, True, False, True),
                         0xfffffff019fb1a30)

    def test_low_exposure_rails_are_detected(self):
        image = np.zeros((275, 202, 3), np.uint8)
        image[140:145, 2:199] = image[260:265, 3:197] = (2, 62, 1)
        word = 0x19fb1a30
        for bit in range(32):
            row, col = divmod(bit, 4)
            y = round(142.5 + (104 + 144 * row) * 119.5 / 1216)
            x = round(2 + (col + .5) * 195 / 4)
            if word >> (31 - bit) & 1:
                image[y-2:y+3, x-4:x+5] = (34, 29, 44)
        self.assertEqual(decode(image, compact=True, tagged=True, critical=True,
                                heartbeat=True), 0xfffffff019fb1a30)

    def test_hd_records(self):
        def hd(word):
            image = np.zeros((275, 202, 3), np.uint8)
            image[133:139, 5:195] = image[257:263, 5:195] = (40, 220, 40)
            for bit in range(32):
                x = round(28 + 47.3 * (bit % 4))
                y = round(146 + 14.65 * (bit // 4))
                if word >> (31-bit) & 1:
                    image[y-4:y+5, x-10:x+10] = 225
            return image
        image = hd(0x9020002c)
        self.assertEqual(decode(image, compact=True, tagged=True, critical=True), 0xfffffff09020002c)
        image[255:] = 0
        self.assertIsNone(decode(image, compact=True, tagged=True, critical=True))
        fields = (0x100e21730, 0x4012345600000003, 0x100baefac, 0x92000007, 1)
        for kind in (1, 2, 3, 4, 5):
            words = []
            for i, data in enumerate(struct.unpack('<16H', struct.pack('<QQQII', *fields))):
                check = (data ^ (data >> 6) ^ (data >> 12) ^ i ^ kind) & 63
                word = 0xe0000000 | check << 22 | i << 18 | data << 2
                words.append(decode(hd(word), compact=True, tagged=True, critical=True))
            self.assertEqual(indexed_record(Counter(words * 3)), (kind, *fields))
            self.assertIsNone(indexed_record(Counter(words * 2)))
            words[0] ^= 0x4000000
            self.assertIsNone(indexed_record(Counter(words * 3)))

        # Low-resolution captures can wash white cells down to 161 while
        # bloom lifts black cells close to 150. Critical pages need the
        # higher threshold so a prefix page remains distinct from its bloom.
        word = 0x7a69dda4
        values = [164 if word >> (31 - bit) & 1 else 96 + (bit * 7 % 55)
                  for bit in range(32)]
        self.assertEqual(decode_values(values, True, False, True),
                         0xfffffff07a69dda4)

    def test_critical_exit(self):
        reason = 0xfffffff091c00414
        self.assertEqual(exit_page(reason), 'critical exit namespace=28 code(low 18 bits)=0x105')
        self.assertEqual(exit_page(0xfffffff080900108), 'critical exit signal=9 status=66')
        self.assertIn("prefix='ini'", exit_page(0xfffffff07a69dda4))
        pid_prefix = (0x60000000 | 24 << 23 | ord('l') << 2 |
                      ord('a') << 9 | ord('u') << 16)
        self.assertEqual(exit_page(pid_prefix, critical_exit_pid_format=True),
                         "critical exit pid(low 6 bits)=24 prefix='lau'")
        self.assertEqual(sum('critical exit pid(low 6 bits)=24' in page for page in exit_pages(
            [0xfffffff090200018] * 3 + [pid_prefix] * 3, {},
            critical_exit_pid_format=True)), 1)
        self.assertIsNone(exit_page(reason | 1))
        self.assertEqual(exit_pages([None, reason, reason], {}), [])

    def test_fatal_display_report(self):
        fields = (0x100e21730, 0x4012345600000003, 0x100baefac, 0x92000007, 1)
        pages = []
        for index, data in enumerate(struct.unpack('<16H', struct.pack('<QQQII', *fields))):
            check = (data ^ (data >> 6) ^ (data >> 12) ^ index ^ 1) & 63
            pages.append(0xfffffff0e0000000 | check << 22 | index << 18 | data << 2)
        words = [0xfffffff091c00414] * 3 + [0xfffffff07a69dda4] * 3 + pages * 3
        report, record, incomplete = fatal_display_report(
            words, {}, user_record=True, record_version=2)
        self.assertFalse(incomplete)
        self.assertEqual(record, (1, *fields))
        self.assertEqual(sum('Complete indexed user exception record' in page for page in report), 1)
        repeated, _, incomplete = fatal_display_report(
            words * 2, {}, user_record=True, record_version=2)
        self.assertFalse(incomplete)
        self.assertEqual(sum('Complete indexed user exception record' in page for page in repeated), 1)
        report, record, incomplete = fatal_display_report(
            words[:6] + pages[:-1] * 3, {}, user_record=True, record_version=2)
        self.assertTrue(incomplete)
        self.assertIsNone(record)
        self.assertFalse(any('Complete indexed user exception record' in page for page in report))

    def test_critical_exit_record(self):
        fields = (35, int.from_bytes(b'init_fea', 'little'),
                  int.from_bytes(b'Aborted\0', 'little'), 0x90200018, 6)
        pages = []
        for index, data in enumerate(struct.unpack('<16H', struct.pack('<QQQII', *fields))):
            check = (data ^ (data >> 6) ^ (data >> 12) ^ index ^ 5) & 63
            pages.append(0xfffffff0e0000000 | check << 22 | index << 18 | data << 2)
        words = [0xfffffff090200018] * 3 + pages * 3
        report, record, incomplete = fatal_display_report(
            words, {}, user_record=True, record_version=2)
        self.assertFalse(incomplete)
        self.assertEqual(record, (5, *fields))
        self.assertTrue(any(
            "Last critical exit pid=35 prefix='init_fea' "
            "description='Aborted' critical exit namespace=2 "
            "code(low 18 bits)=0x6 wait_status=0x6 signal=6 exit_status=0"
            in page for page in report
        ))

    def test_sigabrt_record(self):
        def record_pages(kind, fields):
            pages = []
            for index, data in enumerate(struct.unpack('<16H', struct.pack('<QQQII', *fields))):
                check = (data ^ (data >> 6) ^ (data >> 12) ^ index ^ kind) & 63
                pages.append(0xfffffff0e0000000 | check << 22 | index << 18 | data << 2)
            return pages * 3

        psignal = ((0x100df66d4, 0x100df6574, 0x16f1bbb80, 0x0a406b48, 0x1e8))
        report, record, incomplete = fatal_display_report(
            [0xfffffff090200018] * 3 + record_pages(3, psignal), {},
            user_record=True, record_version=2)
        self.assertFalse(incomplete)
        self.assertEqual(record, (3, *psignal))
        self.assertIn(
            'Last init SIGABRT via psignal pc=0x100df66d4 lr=0x100df6574 '
            'sp=0x16f1bbb80 kernel_caller=0xfffffff00a406b48 syscall_x16=0x1e8',
            report)

        ux = (0x100df66d4, 0x100df6574, 0x16f1bbb80, 0x1000206, 0x0)
        report, record, incomplete = fatal_display_report(
            [0xfffffff090200018] * 3 + record_pages(4, ux), {},
            user_record=True, record_version=2)
        self.assertFalse(incomplete)
        self.assertEqual(record, (4, *ux))
        self.assertIn(
            'Last init SIGABRT via ux_handler pc=0x100df66d4 lr=0x100df6574 '
            'sp=0x16f1bbb80 exception=0x6 code=0x10002 subcode=0x0',
            report)

    def test_partial_fatal_pages_are_not_progress(self):
        progress = frame(0x0a72c918)
        fatal = frame(0x9020002c)
        frames = [progress] * 4 + [fatal] * 4
        words = [decode(image, tagged=True, critical=True) for image in frames]
        remaining = nonfatal_frames(frames, words)
        self.assertEqual(len(remaining), 4)
        self.assertEqual(last_stable(remaining, tagged=True), (0xfffffff00a72c918, 4))

    def test_user_record(self):
        pc, op = 0x123456789c, 0xd65f0fff
        raw = [0x91c00414, 0xa0000000 | (pc & 0xfffffff),
               0xb0000000 | ((op & 0x3ffffff) << 2),
               0xc0000000 | ((pc >> 28) << 2) | ((op >> 26) << 14)]
        words = [decode(frame(x), tagged=True, critical=True) for x in raw] * 3
        def report(seq):
            return exit_pages(seq, {}, user_record=True)
        self.assertEqual(report(words)[-1], 'EXC_ARM_PAC_FAIL user pc=0x123456789c instruction=0xd65f0fff')
        self.assertEqual(len(exit_pages(words, {})), 1)
        self.assertEqual(len(report(words[:-1])), 1)
        self.assertEqual(len(report(words + [words[1] ^ 4] * 3)), 1)
        self.assertEqual(report(words[1:]), [])

    def test_combined_events(self):
        table = {str(i): f'bit{i}' for i in range(14)}
        pc = decode(frame(0xd538200c), tagged=True)
        self.assertEqual(combined_events(pc, table), ['bit0', 'bit1', 'bit11',
                         'successful pread calls after ENOMEM >= 56'])
        self.assertEqual(combined_events(0xfffffff0d50c6004, table)[-1],
                         'last map/spawn errno (low byte)=12')
        self.assertIsNone(combined_events(0xfffffff0d5010004, table))
        self.assertIsNone(combined_events(pc, {}))

    def test_syscall(self):
        self.assertIsNone(syscall_result(0xfffffff05a1003ec, [244, 294, 536]))
        for code, error in ((5, 2), (294, 0), (500, -2)):
            value = 0x5a000000 | code << 12 | (error & 1023) << 2
            self.assertEqual(syscall_result(decode(frame(value), tagged=True, syscall_grid=True)), (code, error))
            for beat in range(4):
                pulsed = value | beat
                plain = decode(frame(pulsed), tagged=True, syscall_grid=True)
                if beat:
                    self.assertIsNone(plain)
                else:
                    self.assertEqual(plain, 0xfffffff000000000 | value)
                self.assertEqual(
                    decode(frame(pulsed), tagged=True, syscall_grid=True, heartbeat=True),
                    0xfffffff000000000 | value,
                )
                self.assertEqual(
                    syscall_result(0xfffffff000000000 | pulsed, heartbeat=True),
                    (code, error),
                )

    def test_events(self):
        table = {'0': 'exec', '1': 'thread', '2': 'cache'}
        pc = decode(frame(0xd5000014), tagged=True)
        self.assertEqual(event_names(pc, table), ['exec', 'cache'])
        self.assertIsNone(event_names(pc, {'0': 'exec'}))
        self.assertIsNone(event_names(0xfffffff0d5000000, table))
        for beat in range(4):
            raw = 0xfffffff0d5000014 | beat
            if beat:
                self.assertIsNone(event_names(raw, table))
            else:
                self.assertEqual(event_names(raw, table), ['exec', 'cache'])
            self.assertEqual(event_names(raw, table, heartbeat=True), ['exec', 'cache'])

    def test_v4_heartbeat_low_bits(self):
        table = {str(i): f'bit{i}' for i in range(14)}
        base = 0xfffffff0d50c6004
        for beat in range(4):
            pulsed = base | beat
            plain = decode(frame(pulsed), tagged=True)
            if beat:
                self.assertIsNone(plain)
            else:
                self.assertEqual(plain, base)
            self.assertEqual(
                decode(frame(pulsed), tagged=True, heartbeat=True),
                base,
            )
            self.assertEqual(
                combined_events(pulsed, table, heartbeat=True)[-1],
                'last map/spawn errno (low byte)=12',
            )

    def test_compact(self):
        image = np.zeros((275, 234, 3), np.uint8)
        image[23:30, 25:160] = image[148:155, 25:160] = (40, 220, 40)
        for i in range(32):
            x, y = 44 + 32 * (i % 4), 37 + 15 * (i // 4)
            image[y-4:y+5, x-8:x+9] = 237 if 0x0a72c918 & (1 << (31-i)) else (155, 215, 155)
        self.assertEqual(decode(image, compact=True, tagged=True), 0xfffffff00a72c918)
        image[:32] = 0
        self.assertIsNone(decode(image, compact=True, tagged=True))

    def test_tags_and_reason(self):
        for error in (0, 2, 13, -2):
            value = 0x0b400000 | (error & 0xffff) << 2
            self.assertEqual(exec_result(decode(frame(value), tagged=True)), error)
        for tag in range(1, 6):
            value = tag << 28 | 0x0aa6ff3c
            self.assertIsNone(decode(frame(value)))
            self.assertEqual(decode(frame(value), tagged=True), 0xfffffff000000000 | value)
        self.assertIsNone(decode(frame(0x6aa6ff3c), tagged=True))
        for truncated in (True, False):
            value = 0x0bc00000 | 3 << 16 | truncated << 15 | 17 << 2
            self.assertEqual(init_reason(decode(frame(value))),
                             dict(namespace=3, code=17, truncated=truncated))
        self.assertIsNone(init_reason(0xfffffff00aa6ff3c))

    def test_layout(self):
        self.assertEqual(layout_status(decode(frame(0x086ac100))),
                         dict(first_matches=True, last_matches=True, manifest=1, windows=0))
        self.assertEqual(layout_status(decode(frame(0x086a4008))),
                         dict(first_matches=False, last_matches=True, manifest=0, windows=2))
        self.assertIsNone(layout_status(0xfffffff00aad883c))

    def test_real_addresses(self):
        for pc in [0x08c1a438, 0x08c18418, 0x09f63664, 0x09f6379c]:
            self.assertEqual(decode(frame(pc)), 0xfffffff000000000 | pc)

    def test_dim_exposure(self):
        image = frame(0x0a1eafd4)
        image[image == 225] = 175
        image[156:167, 95:110] = 153
        self.assertEqual(decode(image), 0xfffffff00a1eafd4)

    def test_consensus(self):
        a, b = frame(0x08c18418), frame(0x09f6379c)
        self.assertIsNone(consensus([a, a]))
        self.assertIsNone(consensus([a, b, a, b, a]))
        self.assertEqual(consensus([a, b, a, a, a]), (0xfffffff008c18418, 4))

    def test_invalid(self):
        for pc in (0, 0xffffffff, 0x09f6379d, 0x03ffffff):
            self.assertIsNone(decode(frame(pc)))
        self.assertIsNone(decode(np.zeros_like(frame(0))))
        self.assertIsNone(decode(None))

    def test_progress(self):
        a, b = frame(0x0a6f5658), frame(0x088923d0)
        self.assertEqual(last_stable([a]*8 + [b, b, b, None]), (0xfffffff0088923d0, 3))
        self.assertIsNone(last_stable([a]*8 + [b, b]))

    def test_ufs(self):
        pc = decode(frame(0x087c3d00))
        self.assertEqual(ufs_status(pc), dict(hc_read=1, enabled=1, hcs_low=15, major=4, minor=0))
        self.assertIsNone(ufs_status(0xfffffff00aad35ec))


if __name__ == '__main__':
    unittest.main()
