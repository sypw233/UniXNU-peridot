"""Record a high-resolution peridot screen crop during a timed probe."""
import json
import os
import time
from pathlib import Path

import cv2
import numpy as np


# Current placement in the 1280x720 camera frame. The whole frame is kept so
# the crop can be recalibrated after the phone is moved.
# The current camera placement shows the complete handset near the center of
# the 1280x720 frame.  The decoder needs a perspective-normalized panel, so
# these are the four screen corners in the full camera frame.  They can be
# overridden with PERIDOT_SCREEN_CORNERS as x0,y0,x1,y1,x2,y2,x3,y3.
DEFAULT_SCREEN_CORNERS = (489, 72, 693, 72, 693, 500, 489, 500)
WARP_SIZE = (202, 275)


def configure_exposure(camera, specification):
    """Keep a bright diagnostic panel from driving the camera into bloom."""
    if specification == "auto":
        accepted = camera.set(cv2.CAP_PROP_AUTO_EXPOSURE, 0.75)
        requested = None
        manual = None
    else:
        try:
            requested = float(specification)
        except ValueError as exc:
            raise RuntimeError("PERIDOT_CAMERA_EXPOSURE must be auto or -13 through -1") from exc
        if not np.isfinite(requested) or not -13 <= requested <= -1:
            raise RuntimeError("PERIDOT_CAMERA_EXPOSURE must be auto or -13 through -1")
        manual = camera.set(cv2.CAP_PROP_AUTO_EXPOSURE, 0.25)
        accepted = camera.set(cv2.CAP_PROP_EXPOSURE, requested)
    return {
        "requested": specification,
        "mode_set_accepted": manual if requested is not None else accepted,
        "exposure_set_accepted": accepted if requested is not None else None,
        "reported_exposure": camera.get(cv2.CAP_PROP_EXPOSURE),
        "reported_auto_exposure": camera.get(cv2.CAP_PROP_AUTO_EXPOSURE),
    }


def parse_crop(spec, width, height):
    try:
        values = tuple(int(value, 0) for value in spec.split(","))
    except ValueError as exc:
        raise RuntimeError("PERIDOT_CROP_HD must be x0,y0,x1,y1") from exc
    if len(values) != 4:
        raise RuntimeError("PERIDOT_CROP_HD must be x0,y0,x1,y1")
    x0, y0, x1, y1 = values
    if not (0 <= x0 < x1 <= width and 0 <= y0 < y1 <= height):
        raise RuntimeError(f"PERIDOT_CROP_HD outside {width}x{height}: {spec}")
    return values


def parse_corners(spec, width, height):
    try:
        values = tuple(float(value) for value in spec.split(","))
    except ValueError as exc:
        raise RuntimeError(
            "PERIDOT_SCREEN_CORNERS must be x0,y0,x1,y1,x2,y2,x3,y3"
        ) from exc
    if len(values) != 8:
        raise RuntimeError(
            "PERIDOT_SCREEN_CORNERS must be x0,y0,x1,y1,x2,y2,x3,y3"
        )
    points = [(values[i], values[i + 1]) for i in range(0, 8, 2)]
    if any(x < 0 or x >= width or y < 0 or y >= height for x, y in points):
        raise RuntimeError(f"PERIDOT_SCREEN_CORNERS outside {width}x{height}")
    return points


def capture(folder):
    camera = cv2.VideoCapture(0, cv2.CAP_DSHOW)
    try:
        camera.set(cv2.CAP_PROP_FRAME_WIDTH, 1280)
        camera.set(cv2.CAP_PROP_FRAME_HEIGHT, 720)
        # A bright OLED screen against a dark room makes the driver's auto
        # exposure wash the panel out (reported -5.0 was still blown out), so
        # default to a fixed manual exposure. PERIDOT_CAMERA_EXPOSURE still
        # accepts "auto" or -13..-1 for a specific diagnostic.
        exposure = configure_exposure(
            camera, os.environ.get("PERIDOT_CAMERA_EXPOSURE", "-8")
        )
        image = None
        for _ in range(40):
            ok, image = camera.read()
            if not ok or image is None:
                raise RuntimeError("Phone camera unavailable")
            if cv2.mean(image)[0] > 2:
                break
            time.sleep(0.08)
        if image is None:
            raise RuntimeError("Phone camera unavailable")

        height, width = image.shape[:2]
        if width < 1000 or height < 600:
            raise RuntimeError(
                f"HD camera mode unavailable, received {width}x{height}"
            )
        metadata = json.loads((folder / "entry.json").read_bytes())
        crop_spec = os.environ.get("PERIDOT_CROP_HD")
        # Keep the old crop metadata for compatibility, while also recording
        # the full-frame screen quadrilateral used by the perspective warp.
        crop = parse_crop(crop_spec, width, height) if crop_spec else (
            int(DEFAULT_SCREEN_CORNERS[0]),
            int(DEFAULT_SCREEN_CORNERS[1]),
            int(DEFAULT_SCREEN_CORNERS[4]),
            int(DEFAULT_SCREEN_CORNERS[5]),
        )
        corner_spec = os.environ.get("PERIDOT_SCREEN_CORNERS")
        corners = parse_corners(corner_spec, width, height) if corner_spec else [
            (DEFAULT_SCREEN_CORNERS[i], DEFAULT_SCREEN_CORNERS[i + 1])
            for i in range(0, 8, 2)
        ]
        fps = 3 if metadata.get('user_record_version') == 2 else 1
        (folder / "camera.json").write_text(
            json.dumps(
                {
                    "frame_size": [width, height],
                    "exposure": exposure,
                    "grid_fps": fps,
                    "crop": list(crop),
                    "crop_source": "PERIDOT_CROP_HD" if crop_spec else "hd-fixed-placement",
                    "screen_corners": corners,
                    "screen_corners_source": (
                        "PERIDOT_SCREEN_CORNERS"
                        if corner_spec
                        else "hd-fixed-placement"
                    ),
                    "warp_size": list(WARP_SIZE),
                },
                indent=2,
            ),
            encoding="utf-8",
        )

        source = np.float32(corners)
        destination = np.float32(
            [(0, 0), (WARP_SIZE[0], 0), WARP_SIZE, (0, WARP_SIZE[1])]
        )
        transform = cv2.getPerspectiveTransform(source, destination)
        start = time.monotonic()
        count = int(os.environ.get("PERIDOT_CAMERA_SECONDS") or metadata.get("watchdog_max_seconds", 540)) + 16
        for index in range(count * fps):
            if (folder / "android-returned").exists() or (folder / 'stop-camera').exists():
                break
            while True:
                ok, image = camera.read()
                if not ok:
                    raise RuntimeError("Phone camera unavailable")
                if time.monotonic() - start >= index / fps:
                    break
            if index % fps == 0:
                cv2.imwrite(str(folder / f"full{index // fps}.jpg"), image)
            warped = cv2.warpPerspective(image, transform, WARP_SIZE)
            if not cv2.imwrite(str(folder / f"grid{index}.jpg"), warped):
                raise OSError("Cannot save camera frame")
    finally:
        camera.release()


if __name__ == "__main__":
    import sys

    capture(Path(sys.argv[1]))
