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


if __name__ == "__main__":
    unittest.main()
