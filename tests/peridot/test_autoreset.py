from pathlib import Path
import sys
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from peridot_recovery import autoreset_metadata, recovery_timing


class AutoresetBuildMetadataTest(unittest.TestCase):
    def setUp(self):
        self.build = (ROOT / "scripts/build-peridot-entry.py").read_text()
        self.timed = (ROOT / "scripts/peridot-timed-test.py").read_text()

    def test_default_is_bounded_and_requires_persistent_log(self):
        for expected in (
            "SHENG_AUTORESET_DEFAULT_SECONDS = 90",
            "'--sheng-autoreset', type=int, default=None",
            "args.sheng_autoreset = (",
            "SHENG_AUTORESET_DEFAULT_SECONDS if args.sheng_log else 0",
            "if args.sheng_autoreset and not args.sheng_log:",
            "not 0 <= args.sheng_autoreset < args.watchdog_idle",
            "so the BootLog timer fires",
            "parser.add_argument('--watchdog-idle'",
            "parser.add_argument('--watchdog-max'",
            "parser.add_argument('--watchdog-grace'",
        ):
            self.assertIn(expected, self.build)
        self.assertIn(
            "f'sheng-autoreset={args.sheng_autoreset}'",
            self.build,
        )

    @unittest.skipUnless((ROOT / "package/BootReset.c").is_file(), "requires the shared UniXNU package sources")
    def test_metadata_matches_gunyah_and_bootloader_behavior(self):
        self.assertIn("report.update(autoreset_metadata(args.sheng_autoreset))", self.build)
        for seconds in (0, 90, 120, 360):
            metadata = autoreset_metadata(seconds)
            self.assertEqual(metadata["sheng_autoreset_seconds"], seconds)
            self.assertEqual(metadata["sheng_autoreset_bootloader"], bool(seconds))
            self.assertIs(metadata["sheng_autoreset_gunyah_armed"], False)
            self.assertIsNone(metadata["sheng_autoreset_gunyah_ping_until_seconds"])
            self.assertIsNone(metadata["sheng_autoreset_gunyah_bite_seconds"])
        # A 60 s Gunyah bite at autoreset+60 used to return to fastboot at
        # ~178 s even with sheng-autoreset=360, before the long CPU1
        # watchdog could report the stalled launchd workqueue. The kernel
        # now only marks the bootloader reset reason and leaves recovery to
        # the CPU1 watchdog.
        boot_log = (ROOT / "package/BootLog.c").read_text()
        self.assertIn("boot_reset_mark_bootloader", boot_log)
        self.assertNotIn("boot_reset_watchdog(autoreset + 60", boot_log)
        self.assertIn("gunyah watchdog left unarmed", boot_log)
        self.assertIn(
            "GunyahWdtTimeoutMs = 60000",
            (ROOT / "package/BootReset.c").read_text(),
        )

    def test_host_accepts_direct_fastboot_and_reports_bounded_deadline(self):
        for expected in (
            "recovery = recovery_timing(j)",
            "if autoreset else",
            "sheng-autoreset={autoreset} ",
            "Autoreset bootloader=",
            "gunyah={recovery['gunyah_state']}",
        ):
            self.assertIn(expected, self.timed)
        for seconds in (90, 120, 360):
            entry = dict(autoreset_metadata(seconds), watchdog_idle_seconds=420,
                         watchdog_max_seconds=900, watchdog_reset_grace_seconds=8)
            self.assertEqual(recovery_timing(entry)["host_deadline_seconds"], 1028)
            self.assertEqual(recovery_timing(entry)["gunyah_state"], "unarmed")

    def test_legacy_gunyah_claim_does_not_shorten_observation(self):
        entry = dict(watchdog_idle_seconds=420, watchdog_max_seconds=900,
                     watchdog_reset_grace_seconds=8, sheng_autoreset_seconds=120,
                     sheng_autoreset_gunyah_bite_seconds=240,
                     sheng_autoreset_gunyah_ping_until_seconds=180)
        result = recovery_timing(entry)
        self.assertEqual(result["host_deadline_seconds"], 1028)
        self.assertEqual(result["gunyah_state"], "unknown")

    def test_invalid_recovery_metadata_is_rejected(self):
        base = dict(autoreset_metadata(120), watchdog_idle_seconds=420,
                    watchdog_max_seconds=900, watchdog_reset_grace_seconds=8)
        for change in (dict(sheng_autoreset_seconds=True),
                       dict(sheng_autoreset_seconds=420),
                       dict(watchdog_reset_grace_seconds=-1),
                       dict(sheng_autoreset_bootloader=False),
                       dict(sheng_autoreset_gunyah_armed="false"),
                       dict(sheng_autoreset_gunyah_bite_seconds=240)):
            with self.subTest(change=change), self.assertRaises(ValueError):
                recovery_timing(dict(base, **change))

    def test_direct_fastboot_requires_a_boot_transition(self):
        for expected in (
            "saw_boot_departed = False",
            "direct_fastboot_returned = False",
            "if not fastboot_visible:",
            "saw_boot_departed = True",
            "if not android_listed and fastboot_visible and elapsed > 12 and saw_boot_departed:",
            "direct_fastboot_returned = True",
            "Device returned to bootloader fastboot",
        ):
            self.assertIn(expected, self.timed)
        self.assertIn("stop_camera('fastboot-returned')", self.timed)
        self.assertIn("stop_camera('android-returned')", self.timed)

    def test_persistent_log_pull_is_preserved_after_fastboot_reset(self):
        block = self.timed[
            self.timed.index(
                "if direct_fastboot_returned and args.persistent_report:"
            ):
        ]
        self.assertIn("rebooting Android once to read BootLog", self.timed)
        self.assertEqual(self.timed.count("connection.reboot_android()"), 1)
        self.assertIn("report_deadline = time.monotonic() + 180", block)
        self.assertIn("result = wait_for_android(report_deadline)", block)
        self.assertIn(
            "if args.persistent_report and report_available:",
            self.timed,
        )
        self.assertIn("collect_persistent_report(folder)", self.timed)
        # A report read is followed by the existing leave-fastboot transition.
        leave = self.timed[self.timed.index("if args.leave_fastboot"):]
        self.assertIn('adb("reboot", "bootloader")', leave)
        self.assertLess(self.timed.index("finish_evidence(folder, persistent_evidence"),
                        self.timed.index("if args.leave_fastboot"))

    @unittest.skipUnless((ROOT / "scripts/unixnu/payload.py").is_file(), "requires the shared UniXNU CLI sources")
    def test_expected_command_line_fits_darwinboot_limit(self):
        args = (
            "-v serial=3 use_contiguous_hint=0 native-source-storage=1 "
            "native-ufs-root=1 sheng-pmgr=2 sheng-log=1 "
            "sheng-log-sync=0 sheng-autoreset=90 sheng-diag=1 "
            "sheng-diag-shots=0 "
            "boot-ui-trace=1 log-sys=1 sheng-diag-export=65 "
            "boot-ui-focus=backboardd boot-ui-focus2=SpringBoard "
            "boot-ui-focus3=launchd_cache_loader boot-ui-focus4=prng_seedctl "
            "cpus=1"
        )
        self.assertLessEqual(len(args.encode("ascii")), 1000)
        self.assertIn(
            "the kernel command line is {len(line)} bytes; the limit is 1000",
            (ROOT / "scripts/unixnu/payload.py").read_text(),
        )

    def test_peridot_samples_boot_and_ui_roles_in_one_run(self):
        expected_args = (
            "boot-ui-focus=backboardd",
            "boot-ui-focus2=SpringBoard",
            "boot-ui-focus3=launchd_cache_loader",
            "boot-ui-focus4=prng_seedctl",
        )
        expected_roles = (
            "launchd",
            "backboardd",
            "SpringBoard",
            "launchd_cache_loader",
            "prng_seedctl",
        )
        for value in expected_args[:2]:
            self.assertIn(f"'{value}'", self.build)
            self.assertIn(value, self.timed)
        self.assertIn("f'boot-ui-focus3={args.trace_role3}'", self.build)
        self.assertIn("f'boot-ui-focus4={args.trace_role4}'", self.build)
        for value in expected_roles:
            self.assertIn(f"'{value}'", self.build)
            if value in expected_roles[:3]:
                self.assertIn(f'"{value}"', self.timed)
        self.assertIn("diag_args.extend([", self.build)
        self.assertIn("trace_roles=[", self.build)
        self.assertNotIn("boot-ui-focus3=fsck", self.build)
        self.assertNotIn("boot-ui-focus4=mount", self.build)
        self.assertNotIn("boot-ui-focus3=fsck", self.timed)
        self.assertNotIn("boot-ui-focus4=mount", self.timed)

    def test_process_probe_supports_five_configured_roles_within_capacity(self):
        probe = (ROOT / "package/BootProcessProbe.c").read_text()
        trace = (ROOT / "package/BootUiTraceProbe.c").read_text()
        export = (ROOT / "package/BootDiagExport.c").read_text()
        self.assertIn("static unsigned trace_slot[10]={1,1,1};", probe)
        self.assertIn(
            'static const char *targets[]={"launchd","backboardd",'
            '"SpringBoard","PreBoard","runningboardd","lsd","keybagd",'
            '"cfprefsd","containermanagerd","kernel_task"};',
            probe,
        )
        for boot_arg, slot in (
            ("boot-ui-focus", 1),
            ("boot-ui-focus2", 2),
            ("boot-ui-focus3", 3),
            ("boot-ui-focus4", 4),
        ):
            self.assertIn(f'PE_parse_boot_argn("{boot_arg}"', probe)
            self.assertIn(f"targets[{slot}]=", probe)
        self.assertIn("#define BT_ROLES 5", trace)
        self.assertIn('"LBSTU"[role]', trace)
        self.assertIn("for (unsigned role = 0; role < 5; ++role)", export)

    def test_no_flash_path_is_added(self):
        self.assertNotIn('"flash"', self.timed)
        self.assertNotIn("'flash'", self.timed)
        self.assertNotIn("fastboot flash", self.timed)


if __name__ == "__main__":
    unittest.main()
