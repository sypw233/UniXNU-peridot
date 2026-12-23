import importlib.util
from pathlib import Path
import unittest

import cv2


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "peridot_gridcam_hd", ROOT / "scripts/peridot-gridcam-hd.py"
)
CAMERA = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(CAMERA)


class FakeCamera:
    def __init__(self, accepted=True):
        self.accepted = accepted
        self.calls = []
        self.values = {cv2.CAP_PROP_EXPOSURE: -4, cv2.CAP_PROP_AUTO_EXPOSURE: -1}

    def set(self, key, value):
        self.calls.append((key, value))
        if self.accepted and key == cv2.CAP_PROP_EXPOSURE:
            self.values[key] = value
        return self.accepted

    def get(self, key):
        return self.values[key]


class GridCameraTest(unittest.TestCase):
    def test_manual_exposure_records_requested_and_actual_values(self):
        camera = FakeCamera()
        record = CAMERA.configure_exposure(camera, "-6")
        self.assertEqual(camera.calls, [
            (cv2.CAP_PROP_AUTO_EXPOSURE, 0.25),
            (cv2.CAP_PROP_EXPOSURE, -6.0),
        ])
        self.assertEqual(record["requested"], "-6")
        self.assertEqual(record["reported_exposure"], -6)
        self.assertEqual(record["reported_auto_exposure"], -1)
        self.assertTrue(record["mode_set_accepted"])
        self.assertTrue(record["exposure_set_accepted"])

    def test_rejected_setting_keeps_actual_value(self):
        camera = FakeCamera(False)
        record = CAMERA.configure_exposure(camera, "-6")
        self.assertFalse(record["exposure_set_accepted"])
        self.assertFalse(record["mode_set_accepted"])
        self.assertEqual(record["reported_exposure"], -4)

    def test_auto_is_explicit_and_does_not_set_manual_exposure(self):
        camera = FakeCamera()
        record = CAMERA.configure_exposure(camera, "auto")
        self.assertEqual(camera.calls, [(cv2.CAP_PROP_AUTO_EXPOSURE, 0.75)])
        self.assertIsNone(record["exposure_set_accepted"])

    def test_invalid_exposure_is_rejected_before_camera_changes(self):
        for value in ("nan", "inf", "-14", "0", "bogus"):
            camera = FakeCamera()
            with self.subTest(value=value), self.assertRaises(RuntimeError):
                CAMERA.configure_exposure(camera, value)
            self.assertEqual(camera.calls, [])

    def test_corner_override_preserves_perspective(self):
        self.assertEqual(CAMERA.parse_corners(
            "512,78,690,78,687,498,486,494", 1280, 720
        ), [(512, 78), (690, 78), (687, 498), (486, 494)])
        with self.assertRaises(RuntimeError):
            CAMERA.parse_corners("0,0,1280,0,1280,720,0,720", 1280, 720)


if __name__ == "__main__":
    unittest.main()
