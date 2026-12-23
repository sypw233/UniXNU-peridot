import importlib.util
from pathlib import Path
import re
import struct
import unittest


ROOT = Path(__file__).resolve().parents[2]


def _equ(source: str) -> dict[str, int]:
    return {
        match.group(1): int(match.group(2))
        for match in re.finditer(
            r"^\s*\.equ\s+(WATCHDOG_[A-Z0-9_]+),\s*(-?\d+)\s*$",
            source,
            re.MULTILINE,
        )
    }


class WatchdogTest(unittest.TestCase):
    def setUp(self):
        self.timer = (ROOT / "scripts/peridot-timer.S").read_text()
        self.caller = (ROOT / "scripts/peridot-caller.S").read_text()
        self.timer_equ = _equ(self.timer)
        self.caller_equ = _equ(self.caller)

    def test_loader_handoff_fields_must_survive_entry_probe_allocation(self):
        spec = importlib.util.spec_from_file_location(
            "peridot_entry_probe", ROOT / "scripts/patch-xnu-entry-probe.py"
        )
        probe = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(probe)
        data = bytearray(0x100)
        struct.pack_into("<IiiII", data, 0, 0xFEEDFACF, 0, 0, 2, 1)
        struct.pack_into(
            "<II16sQQQQ", data, 32, 0x19, 72, b"__TEXT_EXEC", 0x1000, 0x80, 0x80, 0x80
        )
        data[0x88:0x90] = b"XNULDRST"
        probe.load_segments(data)
        address, record = probe.loader_stub_slot(data)
        self.assertEqual(address, 0x1008)
        self.assertEqual(record, b"XNULDRST" + bytes(24))
        self.assertEqual(probe.find_exec_zero_cave(data, 16, address + len(record)), 0x1030)
        data[0x98:0x9C] = bytes.fromhex("7f2303d5")
        with self.assertRaisesRegex(SystemExit, "intact.*handoff record"):
            probe.loader_stub_slot(data)

    def test_limits_are_420_idle_900_absolute_8_grace(self):
        expected = {
            "WATCHDOG_IDLE_SECONDS": 420,
            "WATCHDOG_ABSOLUTE_SECONDS": 900,
            "WATCHDOG_RESET_GRACE_SECONDS": 8,
        }
        self.assertEqual(
            {name: self.timer_equ[name] for name in expected},
            expected,
        )
        self.assertIn("mov x6, #WATCHDOG_IDLE_SECONDS", self.timer)
        self.assertIn("mov x8, #WATCHDOG_ABSOLUTE_SECONDS", self.timer)
        self.assertIn("mov x12, #WATCHDOG_RESET_GRACE_SECONDS", self.timer)

    def test_timer_and_caller_share_one_nonoverlapping_byte_layout(self):
        expected = {
            "WATCHDOG_EVENT_WORD": -4,
            "WATCHDOG_COMMIT_WORD": -8,
            "WATCHDOG_SHOWN_WORD": -12,
            "WATCHDOG_RESET_REASON": -16,
            "WATCHDOG_HEARTBEAT": -20,
            "WATCHDOG_LAST_GRID": -24,
        }
        self.assertEqual(
            {name: self.timer_equ[name] for name in expected},
            expected,
        )
        self.assertEqual(
            {name: self.caller_equ[name] for name in expected},
            expected,
        )
        self.assertEqual(self.caller_equ["WATCHDOG_RESET_SCRATCH"], -32)
        words = sorted((offset, name) for name, offset in expected.items())
        for (left, _), (right, _) in zip(words, words[1:]):
            self.assertEqual(left + 4, right, "watchdog words must be contiguous and disjoint")
        # The 8-byte legacy reset scratch ends exactly where last_grid begins.
        self.assertEqual(
            self.caller_equ["WATCHDOG_RESET_SCRATCH"] + 8,
            expected["WATCHDOG_LAST_GRID"],
        )
        self.assertEqual(self.timer_equ["WATCHDOG_FATAL_WORD"], -36)
        self.assertEqual(
            self.caller_equ["WATCHDOG_FATAL_WORD"] + 4,
            self.caller_equ["WATCHDOG_RESET_SCRATCH"],
        )

    def test_cpu1_receives_grid_base_and_reads_exact_fields(self):
        self.assertIn("ldr x6, =1344*4880", self.timer)
        self.assertIn("add x20, x20, x6", self.timer)
        self.assertIn("mov x3, x20", self.timer)
        self.assertIn("mov x7, x0", self.timer)
        for name in (
            "WATCHDOG_EVENT_WORD",
            "WATCHDOG_COMMIT_WORD",
            "WATCHDOG_SHOWN_WORD",
            "WATCHDOG_RESET_REASON",
            "WATCHDOG_HEARTBEAT",
            "WATCHDOG_LAST_GRID",
        ):
            self.assertIn(f"stur wzr, [x20, #{name}]", self.timer)
        self.assertIn(
            "ldur w11, [x7, #WATCHDOG_COMMIT_WORD]",
            self.timer,
        )
        self.assertIn(
            "ldur w15, [x7, #WATCHDOG_SHOWN_WORD]",
            self.timer,
        )
        self.assertIn(
            "ldur w14, [x7, #WATCHDOG_HEARTBEAT]",
            self.timer,
        )
        self.assertIn("cmp w14, w13", self.timer)
        self.assertIn("mov w13, w14", self.timer)
        self.assertNotIn("2712*4880/16", self.timer)

    def test_bare_timer_interrupt_never_advances_heartbeat(self):
        # CPU1 initializes the heartbeat once; only the caller advances it.
        self.assertEqual(
            self.timer.count("stur wzr, [x20, #WATCHDOG_HEARTBEAT]"),
            1,
        )
        self.assertEqual(
            self.timer.count("[x7, #WATCHDOG_HEARTBEAT]"),
            1,
        )
        self.assertIn(
            "stur w10, [x7, #WATCHDOG_LAST_GRID]",
            self.timer,
        )
        self.assertIn(
            "stur w11, [x7, #WATCHDOG_RESET_REASON]",
            self.timer,
        )

    def test_reset_reasons_and_bounded_grace_end_in_psci_reset(self):
        self.assertRegex(
            self.timer,
            r"(?s)reset_idle:.*?movz w11, #1\s+movk w11, #0xa11d, lsl #16",
        )
        self.assertRegex(
            self.timer,
            r"(?s)reset_absolute:.*?movz w11, #2\s+movk w11, #0xa11d, lsl #16",
        )
        self.assertIn("cmp x6, x8", self.timer)
        self.assertIn("b.hs reset_absolute", self.timer)
        self.assertIn("cmp x6, x4", self.timer)
        self.assertIn("b.hs reset_idle", self.timer)
        self.assertIn("dsb sy", self.timer)
        self.assertIn("madd x12, x5, x12, x6", self.timer)
        self.assertIn("cmp x13, x12", self.timer)
        self.assertIn("movk w0, #0x8400, lsl #16", self.timer)
        self.assertIn("smc #0", self.timer)

    def test_owned_mutex_reset_requires_a_complete_display_and_latches_the_caller(self):
        self.assertIn("stur wzr, [x20, #WATCHDOG_FATAL_WORD]", self.timer)
        self.assertRegex(
            self.caller,
            r"(?s)b\.lo row\s+dsb sy.*?lsr w2, w0, #28\s+cmp w2, #5\s+"
            r"b\.ne check_multipage.*?stur w0, \[x5, #WATCHDOG_FATAL_WORD\]\s+dsb sy",
        )
        self.assertRegex(
            self.timer,
            r"ldur w11, \[x7, #WATCHDOG_FATAL_WORD\]\s+lsr w12, w11, #28\s+"
            r"cmp w12, #5\s+b\.eq reset_owned_mutex",
        )
        self.assertRegex(
            self.timer,
            r"reset_owned_mutex:\s+mov w10, w11\s+movz w11, #3\s+"
            r"movk w11, #0xa11d, lsl #16\s+b store_last_grid",
        )

    def test_every_syscall_return_advances_full_and_low_two_bit_heartbeat(self):
        start = self.caller.index("// Every completed syscall")
        block = self.caller[
            start : self.caller.index("ldp x2, x3, [sp, #16]", start)
        ]
        self.assertIn("ldur w5, [x1, #WATCHDOG_HEARTBEAT]", block)
        self.assertIn("add w5, w5, #1", block)
        self.assertIn("stur w5, [x1, #WATCHDOG_HEARTBEAT]", block)
        self.assertIn("add w5, w4, #1", block)
        self.assertIn("and w5, w5, #3", block)
        self.assertIn("bfi w4, w5, #0, #2", block)
        self.assertIn("stur w6, [x1, #WATCHDOG_EVENT_WORD]", block)
        self.assertIn("stur w6, [x1, #WATCHDOG_COMMIT_WORD]", block)
        for field in (
            "WATCHDOG_RESET_SCRATCH",
            "WATCHDOG_LAST_GRID",
            "WATCHDOG_HEARTBEAT",
            "WATCHDOG_RESET_REASON",
            "WATCHDOG_SHOWN_WORD",
            "WATCHDOG_COMMIT_WORD",
            "WATCHDOG_EVENT_WORD",
        ):
            self.assertIn(f"stur ", self.caller)
            self.assertIn(f"[x1, #{field}]", self.caller)

    def test_entry_metadata_and_host_deadline_follow_timer(self):
        build = (ROOT / "scripts/build-peridot-entry.py").read_text()
        for expected in (
            "WATCHDOG_IDLE_SECONDS = 420",
            "WATCHDOG_MAX_SECONDS = 900",
            "WATCHDOG_RESET_GRACE_SECONDS = 8",
            "WATCHDOG_RESET_REASON_IDLE = 0xA11D0001",
            "WATCHDOG_RESET_REASON_ABSOLUTE = 0xA11D0002",
            "watchdog_idle_seconds=idle",
            "watchdog_max_seconds=maximum",
            "watchdog_reset_grace_seconds=grace",
            "watchdog_progress_sources=['grid', 'syscall-return-heartbeat']",
            "watchdog_reset_reasons=",
            "watchdog_scratch_offsets=WATCHDOG_SCRATCH_OFFSETS",
        ):
            self.assertIn(expected, build)
        timed = (ROOT / "scripts/peridot-timed-test.py").read_text()
        self.assertIn("recovery = recovery_timing(j)", timed)
        self.assertIn('watchdog_idle = recovery["idle"]', timed)
        self.assertIn('watchdog_max = recovery["maximum"]', timed)
        self.assertIn('watchdog_grace = recovery["grace"]', timed)
        self.assertIn("j[\"secondary_timer_seconds\"] == (watchdog_idle if adaptive else 60)", timed)


if __name__ == "__main__":
    unittest.main()
