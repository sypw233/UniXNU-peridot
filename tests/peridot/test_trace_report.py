import importlib.util
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


def load_module():
    path = ROOT / "scripts" / "peridot-trace-report.py"
    spec = importlib.util.spec_from_file_location("peridot_trace_report", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


report_module = load_module()


class TraceReportTest(unittest.TestCase):
    def test_boot_task_transitions_keep_missing_completions_unproven(self):
        def event(clock, name, message, subsystem='launchd'):
            return (f'[System Event] [{clock}] [INFO] [Subsystem: {subsystem}] '
                    f'[Event: {name}] {message}')
        text = '\n'.join([
            event(1, 'mount-phase-1', 'Doing boot task'),
            event(2, 'mount-phase-1', 'Finished boot task'),
            event(3, 'exclaves-boot', 'Doing boot task'),
            event(4, 'restore-datapartition', 'Doing boot task'),
            event(5, 'restore-datapartition', 'optional boot task not present'),
            event(6, 'dirs_cleaner-usr', 'Skipping boot-task'),
            event(7, 'unrelated', 'Doing boot task', subsystem='other'),
            event(8, 'unfinished-line', 'Doing boot ta'),
        ])
        result = report_module.parse_launchd_boot_tasks(text)
        tasks = {task['name']: task for task in result['tasks']}
        self.assertEqual(tasks['mount-phase-1']['last_observation'], 'finished')
        self.assertEqual(tasks['restore-datapartition']['last_observation'], 'optional-absent')
        self.assertEqual(tasks['dirs_cleaner-usr']['last_observation'], 'skipped')
        self.assertEqual(result['unfinished_observations'], ['exclaves-boot'])
        self.assertNotIn('unrelated', tasks)
        self.assertNotIn('unfinished-line', tasks)
        self.assertNotIn('failed', [task['last_observation'] for task in tasks.values()])

    def test_boot_task_parser_handles_interleaving_and_restarts(self):
        def event(clock, message):
            return (f'[System Event] [{clock}] [INFO] [Subsystem: launchd] '
                    f'[Event: cache-loader] {message}')
        text = ('kernel prefix' + event(1, 'Doing boot task')
                + event(2, 'Finished boot task') + '\n'
                + event(3, 'Doing boot task') + '\n'
                + event(4, 'waiting for child'))
        result = report_module.parse_launchd_boot_tasks(text)
        task, = result['tasks']
        self.assertEqual(task['starts'], 2)
        self.assertEqual(task['last_observation'], 'started')
        self.assertEqual(task['events'][-1]['message'], 'waiting for child')
        self.assertEqual(task['events'][0]['message'], 'Doing boot task')
        self.assertEqual(task['events'][1]['message'], 'Finished boot task')

    def test_boot_task_observations_are_in_text_and_json_report(self):
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            (folder / 'slots.txt').write_text('#slot 1 t=1s tag=\n')
            (folder / 'log.bin').write_bytes(b'')
            (folder / 'msgbuf.txt').write_text(
                '[System Event] [123] [INFO] [Subsystem: launchd] '
                '[Event: launchd_cache_loader] Doing boot task\n')
            report = report_module.parse_report(folder / 'slots.txt')
            self.assertEqual(report['launchd_boot_tasks']['unfinished_observations'],
                             ['launchd_cache_loader'])
            text = report_module.format_report(report)
            self.assertIn('launchd_cache_loader last=started', text)
            self.assertIn('Missing completion records do not establish a task failure', text)
            self.assertTrue(json.dumps(report))

    def test_key_message_markers_are_exposed_from_persistent_msgbuf(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            slots = run / "slots.txt"
            slots.write_text("#slot 1 t=4s tag=\n", encoding="utf-8")
            (run / "msgbuf.txt").write_text(
                "ordinary kernel line\n"
                "Boot task failed: init-exclavekit\n"
                "[peridot-init-signal] signal=6 pc=0x1234 lr=0x5678 sp=0x9abc\n"
                "[peridot-ui-exit] pid=65 proc=backboardd signal=11 status=0 has_reason=0 "
                "ns=0 code=0x0 flags=0x0 self_exit=1 exception=1 exception_code=0x1 "
                "exception_subcode=0x1000\n"
                "ordinary trailing line\n",
                encoding="utf-8",
            )
            header = bytearray(4096)
            struct.pack_into("<8sII", header, 0, b"SHLOG001", 4, 192)
            struct.pack_into("<I", header, 84, 2)
            (run / "log.bin").write_bytes(header)

            report = report_module.parse_report(slots)
            self.assertEqual(
                report["diagnostics"]["source"], str(run / "msgbuf.txt")
            )
            self.assertEqual(len(report["diagnostics"]["lines"]), 3)
            formatted = report_module.format_report(report)
            self.assertIn("Boot task failed: init-exclavekit", formatted)
            self.assertIn("[peridot-init-signal] signal=6", formatted)
            self.assertIn("[peridot-ui-exit] pid=65 proc=backboardd signal=11", formatted)

    def test_only_committed_panic_tail_is_reported(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            slots = run / "slots.txt"
            slots.write_text("#slot 1 t=4s tag=\n", encoding="utf-8")
            msg = run / "msgbuf.txt"
            msg.write_text("kernel log\n[panic] initproc exited -- namespace 2\n"
                           "[user-record] kind=1 pc=1234\n", encoding="utf-8")
            header = bytearray(4096)
            struct.pack_into("<8sII", header, 0, b"SHLOG001", 4, 192)
            for state in (2, 5):
                struct.pack_into("<I", header, 84, state)
                (run / "log.bin").write_bytes(header)
                report = report_module.parse_report(slots)
                if state == 2:
                    self.assertNotIn("panic", report)
                else:
                    self.assertEqual(report["panic"]["source"], str(msg))
                    self.assertIn("[user-record] kind=1 pc=1234", report["panic"]["text"])
                    self.assertIn("[panic] initproc exited", report_module.format_report(report))
            msg.write_text("[user-record] old\nunrelated trailing line\n", encoding="utf-8")
            self.assertNotIn("panic", report_module.parse_report(slots))

    def test_latest_recorded_slot_wins_over_export_extraction_time(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Path(temporary)
            (run / 'log.bin').write_bytes(b'')
            slots = run / 'slots.txt'
            slots.write_text('#slot 50 t=100s tag=\n')
            export = run / 'diag/files/kernel.rings.txt'
            export.parent.mkdir(parents=True)
            export.write_text('#slot 33 t=66s tag=\n')
            os.utime(slots, ns=(1000, 1000))
            os.utime(export, ns=(2000, 2000))
            report = report_module.parse_report(run)
            self.assertEqual(report['source'], str(slots))
            self.assertEqual(report['format']['snapshot_time'], '100s')
            self.assertEqual(report_module._find_trace_file(export), export)

    def test_capture_directory_excludes_preboot_baseline(self):
        with tempfile.TemporaryDirectory() as temporary:
            capture = Path(temporary)
            before = capture / 'persistent-before/run'
            after = capture / 'persistent/run'
            for run, uptime in ((before, 500), (after, 40)):
                run.mkdir(parents=True)
                (run / 'log.bin').write_bytes(b'')
                (run / 'slots.txt').write_text(f'#slot 1 t={uptime}s tag=\n')
            os.utime(before / 'slots.txt', ns=(2000, 2000))
            os.utime(after / 'slots.txt', ns=(1000, 1000))
            self.assertEqual(report_module._find_trace_file(capture), after / 'slots.txt')

    def test_uptime_is_not_compared_across_different_runs(self):
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary)
            for name, uptime, stamp in (('old', 500, 1000), ('new', 40, 2000)):
                run = parent / name
                run.mkdir()
                (run / 'log.bin').write_bytes(b'')
                slots = run / 'slots.txt'
                slots.write_text(f'#slot 1 t={uptime}s tag=\n')
                os.utime(slots, ns=(stamp, stamp))
            self.assertEqual(report_module._find_trace_file(parent), parent / 'new/slots.txt')

    def test_bootlog_attribution_requires_new_id_and_window(self):
        with tempfile.TemporaryDirectory() as temporary:
            baseline = Path(temporary) / "before"
            capture = Path(temporary) / "after"
            baseline.mkdir()
            capture.mkdir()
            initial = {
                "serial": "peridot-serial",
                "device": "/dev/block/by-name/unixnu",
                "layout": {"first": 50, "last": 100},
                "window_sha256": "old",
                "header": {"boot_id": 10},
                "recovered_header": False,
            }
            (baseline / "pull.json").write_text(json.dumps(initial), encoding="utf-8")
            for changes, reason in (
                ({}, "unchanged"),
                ({"window_sha256": "new"}, "previous boot ID"),
                ({"serial": "other"}, "different devices"),
                ({"window_sha256": "new", "header": {"boot_id": 11}, "recovered_header": True},
                 "verified new boot ID"),
            ):
                with self.subTest(changes=changes):
                    (capture / "pull.json").write_text(
                        json.dumps(initial | changes), encoding="utf-8"
                    )
                    with self.assertRaisesRegex(ValueError, reason):
                        report_module.require_new_bootlog(baseline, capture)
            (capture / "pull.json").write_text(
                json.dumps(initial | {"window_sha256": "new", "header": {"boot_id": 11}}),
                encoding="utf-8",
            )
            report_module.require_new_bootlog(baseline, capture)

    def test_new_trace_export_and_syscall_names(self):
        text = """\
# boot-args seen by the kernel: length 127 first32 [-v serial=3 boot-ui-focus=backbo] last32 [ader boot-ui-focus4=prng_seedctl]
# autoreset: armed=0s probe_ok=1 tried=0 tried_at=0s held_by_write_errors=0 diag_export_at=50s now=51s
# process sample: passes=7 seen=3 attempts=7 busy=0 (last complete pass; never waits for the worker)
PROC0 launchd p1 n4 r1 w3 b0 t4 s1/31 W0 C0 U100894f94 +288c000
# user stacks: role order from entry.json trace_roles (L/B/S/T/U); raw user addresses
STKL p1 cache+288c000 image=1005a4000 pc=23a793d28 lr=18a7a9740 fperr=0 peer=-1/e1
STKL trap=423 x0=1f03 x1=0 x2=1 x3=1 x4=1
STKL 01 18a7a8838 1b1392e78 182dca9f4 0 0 0 0 0
STKL K st=1 hint=3 pri=37 ev=deadbeef
STKL K01 6cbd5f00a406b48 dfa064300a2101b4 1111111111111111 2222222222222222 3333333333333333 4444444444444444
STKL K07 5555555555555555 0 0 0 0 0
STKL#2 x2 p-1() 23a784a80 182dc7284 182dc6910 0 0 0 0 0
STKT p2 cache+288c000 image=100600000 pc=100000100 lr=1000000f8 fperr=0 peer=-1/e1 last=1
STKT trap=92 x0=4e x1=61 x2=16f847438 x3=0 x4=65
STKU p3 cache+288c000 image=100700000 pc=100000200 lr=1000001f8 fperr=0 peer=-1/e1
STKU trap=153 x0=3 x1=16f847470 x2=4000 x3=0 x4=0
STKB p4 cache+288c000 image=100800000 pc=100000300 lr=1000002f8 fperr=0 peer=-1/e1
STKB trap=536 x0=2 x1=16f849f90 x2=0 x3=0 x4=0
STKS p5 cache+288c000 image=100900000 pc=100000400 lr=1000003f8 fperr=0 peer=-1/e1
STKS trap=244 x0=1 x1=0 x2=0 x3=0 x4=0
# user hot/trapped threads: HOT, TRP, CPU, HOTK and HOTR rows; raw user and kernel addresses
CPUL p1 tid=dd cpu=466/1000 sw/s=5490 pc=23a793d28 lr=18a7a9740 18a7a8838 1b1392e78
HOT+ dd 182dca9f4 0 0 0 0 0 0 0 0 0 0 0
HOTK dd st=4 hint=0 pri=37 ev=0 6cbd5f00a406b48 dfa064300a2101b4
TRPT p2 tid=ee sw/s=100 peer=-1 pc=100000100 lr=1000000f8 1000000e0
HOTR ee trap=423 x0=1f03 x1=0 x2=1
"""
        entry = {
            "kernel_args": (
                "-v serial=3 boot-ui-focus=backboardd "
                "boot-ui-focus2=SpringBoard "
                "boot-ui-focus3=launchd_cache_loader "
                "boot-ui-focus4=prng_seedctl"
            ),
            "trace_roles": [
                "launchd",
                "backboardd",
                "SpringBoard",
                "launchd_cache_loader",
                "prng_seedctl",
            ],
        }
        report = report_module.parse_trace_text(text, entry)

        self.assertTrue(report["format"]["new_trace_export"])
        self.assertFalse(report["format"]["legacy_slots"])
        self.assertEqual(report["process_sample"], {"passes": 7, "seen": 3, "attempts": 7, "busy": 0})
        self.assertEqual(report["boot"]["length"], 127)
        self.assertEqual(report["boot"]["full"], entry["kernel_args"])
        self.assertEqual(report["autoreset"]["diag_export_at_seconds"], 50)
        self.assertEqual(report["processes"][0]["name"], "launchd")
        self.assertEqual(report["processes"][0]["pid"], 1)
        self.assertEqual(report["processes"][0]["threads"], 4)
        self.assertEqual(report["processes"][0]["state"], "0x1")
        self.assertEqual(report["processes"][0]["priority"], 31)
        self.assertEqual(report["processes"][0]["user_pc"], "0x100894f94")
        self.assertEqual(report["processes"][0]["cache_slide"], "0x288c000")
        self.assertEqual(
            [(item["char"], item["name"]) for item in report["trace_roles"]],
            [
                ("L", "launchd"),
                ("B", "backboardd"),
                ("S", "SpringBoard"),
                ("T", "launchd_cache_loader"),
                ("U", "prng_seedctl"),
            ],
        )
        launchd = report["roles"]["L"]
        self.assertEqual(launchd["pid"], 1)
        self.assertEqual(launchd["cache_slide"], "0x288c000")
        self.assertEqual(launchd["trap_number"], 423)
        self.assertEqual(launchd["trap_name"], "__semwait_signal_nocancel")
        self.assertEqual(launchd["registers"]["x0"], "0x1f03")
        self.assertEqual(
            launchd["frames"],
            ["0x18a7a8838", "0x1b1392e78", "0x182dca9f4", "0x0", "0x0", "0x0", "0x0", "0x0"],
        )
        self.assertEqual(launchd["other_rows"], [])
        self.assertEqual(len(launchd["raw_rows"]), 7)
        self.assertEqual(launchd["kernel_state"], "0x1")
        self.assertEqual(launchd["kernel_hint"], 3)
        self.assertEqual(launchd["kernel_priority"], 37)
        self.assertEqual(launchd["kernel_event"], "0xdeadbeef")
        self.assertEqual(
            launchd["kernel_frames"],
            [
                "0x6cbd5f00a406b48",
                "0xdfa064300a2101b4",
                "0x1111111111111111",
                "0x2222222222222222",
                "0x3333333333333333",
                "0x4444444444444444",
                "0x5555555555555555",
                "0x0",
                "0x0",
                "0x0",
                "0x0",
                "0x0",
            ],
        )
        self.assertEqual(len(launchd["thread_groups"]), 1)
        self.assertEqual(launchd["thread_groups"][0]["threads"], 2)
        self.assertEqual(launchd["thread_groups"][0]["peer_pid"], -1)
        self.assertEqual(launchd["thread_groups"][0]["pc"], "0x23a784a80")
        self.assertEqual(launchd["thread_groups"][0]["lr"], "0x182dc7284")
        self.assertEqual(launchd["thread_groups"][0]["frames"][0], "0x182dc6910")
        self.assertEqual(report["roles"]["T"]["name"], "launchd_cache_loader")
        self.assertTrue(report["roles"]["T"]["last_observed"])
        self.assertFalse(report["roles"]["L"]["last_observed"])
        self.assertEqual(report["roles"]["T"]["trap_name"], "fcntl")
        self.assertEqual(report["roles"]["S"]["trap_name"], "posix_spawn")
        self.assertEqual(report["roles"]["U"]["name"], "prng_seedctl")
        self.assertEqual(report["roles"]["U"]["trap_name"], "pread")
        self.assertEqual(report["roles"]["B"]["trap_name"], "shared_region_map_and_slide_2_np")

        hot = launchd["hot_rows"]
        self.assertEqual([row["kind"] for row in hot], ["CPU", "HOT+", "HOTK"])
        self.assertEqual(hot[0]["cpu_permille"], 466)
        self.assertEqual(hot[0]["switches_per_second"], 5490)
        self.assertEqual(hot[0]["role"], "L")
        self.assertEqual(hot[1]["role"], "L")
        self.assertEqual(hot[2]["role"], "L")
        self.assertEqual(hot[2]["kernel_frames"][0], "0x6cbd5f00a406b48")
        self.assertEqual(report["roles"]["T"]["hot_rows"][1]["trap_name"], "__semwait_signal_nocancel")
        summary = report_module.format_report(report)
        self.assertIn("[L] launchd", summary)
        self.assertIn("trap 423 (__semwait_signal_nocancel)", summary)
        self.assertIn("kernel state st=0x1 hint=3 pri=37 ev=0xdeadbeef", summary)
        self.assertIn("[T] launchd_cache_loader", summary)
        self.assertIn("last_observed=true", summary)
        self.assertIn("[U] prng_seedctl", summary)

    def test_default_roles_match_peridot_boot_configuration(self):
        self.assertEqual(
            report_module.DEFAULT_ROLE_NAMES,
            (
                "launchd",
                "backboardd",
                "SpringBoard",
                "launchd_cache_loader",
                "prng_seedctl",
            ),
        )

    def test_syscall_names(self):
        expected = {
            92: "fcntl",
            153: "pread",
            423: "__semwait_signal_nocancel",
            536: "shared_region_map_and_slide_2_np",
        }
        for number, name in expected.items():
            self.assertEqual(report_module.trap_name(number), name)
        self.assertEqual(report_module.trap_name(-31), "mach_msg_trap")
        self.assertEqual(report_module.trap_name(9999), "syscall_9999")

    def test_legacy_kernel_rings_without_new_markers(self):
        text = """\
# boot-args seen by the kernel: length 123 first32 [-v serial=3] last32 [native-ufs-root=1]
# autoreset: armed=0s probe_ok=1 tried=0 tried_at=0s held_by_write_errors=0 diag_export_at=65s now=66s
# queue priorities: Q <pid> <foreground> <background> (total 0)
"""
        report = report_module.parse_trace_text(text, {"trace_roles": ["launchd"]})
        self.assertFalse(report["format"]["new_trace_export"])
        self.assertEqual(report["boot"]["length"], 123)
        self.assertTrue(report["warnings"])
        self.assertIn("legacy diagnostic file", report["warnings"][0])
        for char in report_module.ROLE_CHARS:
            self.assertFalse(report["roles"][char]["present"])

    def test_legacy_slots_uses_last_complete_snapshot_and_entry_roles(self):
        text = """\
#slot 1 t=20s tag=
[stacks]
STKL p1 cache+ffffffff image=1005a4000 pc=1008496d4 lr=100849574 fperr=0 peer=-1/e1
STKL trap=92 x0=2f x1=61 x2=16f847438 x3=0 x4=65
STKL 01 1008c5584 1008c5140 0 0 0 0 0 0
[hot]
CPUL p1 tid=dd cpu=940/1000 sw/s=4348 pc=1008496d4 lr=100849574 1008c5584

#slot 2 t=74s tag=
[stacks]
STKL p1 cache+288c000 image=1005a4000 pc=23a793d28 lr=18a7a9740 fperr=0 peer=-1/e1
STKL trap=423 x0=1f03 x1=0 x2=1 x3=1 x4=1
STKL 01 18a7a8838 1b1392e78 0 0 0 0 0 0
STKT p2 cache+288c000 image=100600000 pc=100000100 lr=1000000f8 fperr=0 peer=-1/e1
STKT trap=153 x0=3 x1=16f847470 x2=4000 x3=0 x4=0
[hot]
HOTL p1 tid=dd sw/s=754 peer=-1 pc=23a793d28 lr=18a7a9740 18a7a8838
"""
        entry = {
            "kernel_args": "-v serial=3 boot-ui-focus3=init_exclavekit boot-ui-focus4=keybagd",
            "trace_roles": ["launchd", "backboardd", "SpringBoard", "init_exclavekit", "keybagd"],
        }
        report = report_module.parse_trace_text(text, entry)
        self.assertTrue(report["format"]["legacy_slots"])
        self.assertFalse(report["format"]["new_trace_export"])
        self.assertEqual(report["format"]["snapshot_slot"], 2)
        self.assertEqual(report["roles"]["L"]["trap_number"], 423)
        self.assertEqual(report["roles"]["L"]["frames"][0], "0x18a7a8838")
        self.assertEqual(report["roles"]["L"]["thread_groups"], [])
        self.assertEqual(report["roles"]["T"]["name"], "init_exclavekit")
        self.assertEqual(report["roles"]["T"]["trap_name"], "pread")
        self.assertEqual(report["roles"]["U"]["name"], "keybagd")
        self.assertEqual(report["roles"]["L"]["hot_rows"][0]["switches_per_second"], 754)
        self.assertIn(
            "roles: L=launchd B=backboardd S=SpringBoard "
            "T=init_exclavekit U=keybagd",
            report_module.format_report(report),
        )

    def test_role_fallback_from_boot_args_without_trace_roles(self):
        text = """\
# boot-args seen by the kernel: length 80 first32 [boot-ui-focus=backboardd] last32 [boot-ui-focus4=mount]
STKT p3 cache+0 image=1 pc=2 lr=3 fperr=0 peer=-1/e1
STKU p4 cache+0 image=1 pc=2 lr=3 fperr=0 peer=-1/e1
"""
        entry = {
            "kernel_args": (
                "boot-ui-focus=backboardd boot-ui-focus2=PreBoard "
                "boot-ui-focus3=fsck boot-ui-focus4=mount"
            )
        }
        report = report_module.parse_trace_text(text, entry)
        self.assertEqual(
            [item["name"] for item in report["trace_roles"]],
            ["launchd", "backboardd", "PreBoard", "fsck", "mount"],
        )
        self.assertIn("no usable trace_roles", report["warnings"][0])
        self.assertEqual(report["roles"]["T"]["name"], "fsck")
        self.assertEqual(report["roles"]["U"]["name"], "mount")

    def test_path_discovery_finds_entry_and_slots(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / "capture"
            nested = capture / "persistent" / "run"
            nested.mkdir(parents=True)
            entry = {
                "trace_roles": [
                    "launchd",
                    "backboardd",
                    "SpringBoard",
                    "launchd_cache_loader",
                    "prng_seedctl",
                ],
                "kernel_args": "-v serial=3",
            }
            (capture / "entry.json").write_text(json.dumps(entry))
            (nested / "slots.txt").write_text(
                "#slot 1 t=10s tag=\nSTKL p1 cache+0 image=1 pc=2 lr=3 fperr=0 peer=-1/e1\n"
            )
            report = report_module.parse_report(nested / "slots.txt")
            self.assertEqual(report["entry"], str(capture / "entry.json"))
            self.assertEqual(
                report["roles"]["T"]["name"], "launchd_cache_loader"
            )


if __name__ == "__main__":
    unittest.main()
