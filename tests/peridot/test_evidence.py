import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from peridot_evidence import finish_evidence, grid_modes, persistent_report, select_evidence


class EvidenceTest(unittest.TestCase):
    def test_fresh_report_is_primary_and_grid_is_retained(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Mock()
            result = finish_evidence(temporary, {"status": "verified"}, True, run=run)
            self.assertEqual(result["primary_source"], "persistent-log")
            self.assertFalse(result["grid"]["fallback"])
            run.assert_not_called()
            self.assertEqual(json.loads((Path(temporary) / "evidence.json").read_text()), result)

    def test_log_failures_select_fallback(self):
        for status in ("excluded", "unavailable", "disabled"):
            with self.subTest(status=status):
                choice = select_evidence({"status": status, "reason": "test reason"}, True)
                self.assertEqual(choice["primary_source"], "camera-grid")
                self.assertTrue(choice["grid"]["fallback"])
                self.assertEqual(choice["grid"]["reason"], "test reason")

    def test_no_camera_does_not_claim_fallback(self):
        choice = select_evidence({"status": "excluded"}, False)
        self.assertEqual(choice["primary_source"], "none")
        self.assertFalse(choice["grid"]["fallback"])

    def test_report_requires_baseline_and_saves_rejection(self):
        for code, status in ((0, "verified"), (2, "excluded"), (1, "unavailable")):
            with self.subTest(code=code), tempfile.TemporaryDirectory() as temporary:
                run = Mock(return_value=subprocess.CompletedProcess([], code, "report text"))
                result = persistent_report(temporary, run=run)
                self.assertEqual(result["status"], status)
                command = run.call_args.args[0]
                self.assertEqual(command[command.index("--baseline") + 1],
                                 str(Path(temporary) / "persistent-before"))
                self.assertEqual((Path(temporary) / result["report"]).read_text(), "report text")

    def test_missing_baseline_is_rejected_by_real_report(self):
        with tempfile.TemporaryDirectory() as temporary:
            self.assertEqual(persistent_report(temporary)["status"], "excluded")

    def test_grid_process_success_is_not_a_decoding_claim(self):
        with tempfile.TemporaryDirectory() as temporary:
            run = Mock(return_value=subprocess.CompletedProcess([], 0, "No reliable caller grid\n"))
            result = finish_evidence(temporary, {"status": "unavailable"}, True, run=run)
            self.assertEqual(result["grid"]["status"], "completed")
            self.assertNotIn("verified", result["grid"])
            self.assertIn("No reliable", (Path(temporary) / "grid-report.txt").read_text())

    def test_decoder_failure_is_recorded(self):
        for failure in (OSError("camera file missing"), subprocess.TimeoutExpired("decoder", 120)):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temporary:
                result = finish_evidence(temporary, {"status": "unavailable"}, True,
                                         run=Mock(side_effect=failure))
                self.assertEqual(result["grid"]["status"], "failed")
                self.assertIn("error", result["grid"])

    def test_full_frame_requires_supported_metadata_and_numbered_frame(self):
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            (folder / "full1.jpg").touch()
            for metadata in ({}, {"grid_version": 2}, None, []):
                (folder / "entry.json").write_text(json.dumps(metadata))
                self.assertEqual(grid_modes(folder), ["crop"])
            for version in (3, 4):
                (folder / "entry.json").write_text(json.dumps({"grid_version": version}))
                self.assertEqual(grid_modes(folder), ["full-frames", "crop"])
            (folder / "full1.jpg").unlink()
            (folder / "full-preview.jpg").touch()
            self.assertEqual(grid_modes(folder), ["crop"])
            (folder / "entry.json").write_text("{invalid")
            self.assertEqual(grid_modes(folder), ["crop"])

    def test_full_frame_success_does_not_decode_crop(self):
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            (folder / "full1.jpg").touch()
            (folder / "entry.json").write_text('{"grid_version": 4}')
            run = Mock(return_value=subprocess.CompletedProcess([], 0, "full report"))
            result = finish_evidence(folder, {"status": "unavailable"}, True, run=run)
            self.assertEqual(run.call_count, 1)
            self.assertIn("--full-frames", run.call_args.args[0])
            self.assertEqual(result["grid"]["mode"], "full-frames")
            self.assertEqual((folder / "grid-report-full-frames.txt").read_text(), "full report")

    def test_full_frame_failure_falls_back_without_combining_votes(self):
        for failure in (subprocess.CompletedProcess([], 1, "No reliable caller grid"),
                        subprocess.TimeoutExpired("decoder", 120)):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temporary:
                folder = Path(temporary)
                (folder / "full1.jpg").touch()
                (folder / "entry.json").write_text('{"grid_version": 4}')
                run = Mock(side_effect=[failure, subprocess.CompletedProcess([], 0, "crop report")])
                result = finish_evidence(folder, {"status": "unavailable"}, True, run=run)
                self.assertEqual(run.call_count, 2)
                self.assertNotIn("--full-frames", run.call_args.args[0])
                self.assertEqual(result["grid"]["mode"], "crop")
                self.assertEqual(result["grid"]["status"], "completed")
                self.assertNotIn("error", result["grid"])
                self.assertEqual(result["grid"]["attempts"][0]["status"], "failed")
                self.assertEqual((folder / "grid-report.txt").read_text(), "crop report")
                if not isinstance(failure, Exception):
                    self.assertEqual((folder / "grid-report-full-frames.txt").read_text(), failure.stdout)

    def test_fresh_log_skips_both_camera_paths(self):
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            (folder / "full1.jpg").touch()
            (folder / "entry.json").write_text('{"grid_version": 4}')
            run = Mock()
            result = finish_evidence(folder, {"status": "verified"}, True, run=run)
            run.assert_not_called()
            self.assertNotIn("attempts", result["grid"])


if __name__ == "__main__":
    unittest.main()
