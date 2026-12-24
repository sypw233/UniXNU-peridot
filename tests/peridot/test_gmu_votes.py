import copy
import importlib.util
import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "prepare_peridot_gmu", ROOT / "scripts/prepare-peridot-gmu.py"
)
GMU = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GMU)


class GmuVotesTest(unittest.TestCase):
    def setUp(self):
        self.data = json.loads(
            (ROOT / "scripts/data/peridot-gpu-inputs.json").read_text()
        )

    def test_recorded_gpu_opps_are_hfi_ascending(self):
        GMU.validate_recorded_opps(self.data)
        entries = self.data["dt"]["gpu_opps"]
        frequencies = [entry["hz"] for entry in entries]
        levels = [entry["level"] for entry in entries]
        self.assertEqual(frequencies, sorted(frequencies))
        self.assertEqual(levels, sorted(levels))
        self.assertEqual(entries[0]["hz"], 0)
        self.assertEqual(entries[0]["level"], 0)

    def test_descending_gpu_opps_are_rejected(self):
        data = copy.deepcopy(self.data)
        data["dt"]["gpu_opps"].reverse()
        with self.assertRaises(SystemExit):
            GMU.validate_recorded_opps(data)

    def test_a735_rsc_setup_uses_non_a740_sequence(self):
        GMU.validate_recorded_rsc(self.data)
        setup = [tuple(write) for write in self.data["registers"]["rsc_setup"]]
        self.assertIn((1, 0x48, 0x80000000), setup)
        self.assertNotIn((1, 0x48, 0x80000021), setup)
        self.assertEqual(
            [offset for window, offset, _ in setup if window == 1 and offset >= 0x600],
            [0x600, 0x604, 0x608, 0x60c, 0x610],
        )
        self.assertFalse(
            any(window == 1 and 0x550 <= offset <= 0x560 for window, offset, _ in setup)
        )

    def test_a740_rsc_setup_is_rejected(self):
        data = copy.deepcopy(self.data)
        setup = data["registers"]["rsc_setup"]
        setup[6][2] = 0x80000021
        setup[12][1] = 0x550
        with self.assertRaises(SystemExit):
            GMU.validate_recorded_rsc(data)


if __name__ == "__main__":
    unittest.main()
