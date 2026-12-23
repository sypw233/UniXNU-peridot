"""Record the calibrated phone area during a timed peridot probe."""
import sys
import json
import os
import time
from pathlib import Path

import cv2


# Current desk placement after the phone was moved. The full frame is still
# saved alongside every grid frame, so this can be recalibrated without losing
# the raw evidence.
DEFAULT_CROP = (210, 35, 370, 350)


def parse_crop(crop_spec, width, height):
    try:
        crop = tuple(int(value, 0) for value in crop_spec.split(','))
        if len(crop) != 4:
            raise ValueError
    except ValueError as exc:
        raise RuntimeError(
            'PERIDOT_CROP must be x0,y0,x1,y1 pixel coordinates'
        ) from exc
    x0, y0, x1, y1 = crop
    if not (0 <= x0 < x1 <= width and 0 <= y0 < y1 <= height):
        raise RuntimeError(
            f'PERIDOT_CROP outside {width}x{height}: {crop_spec}'
        )
    return crop


def capture(folder):
    camera = cv2.VideoCapture(0, cv2.CAP_DSHOW)
    try:
        # Discard startup frames. DirectShow can return an all-black frame for
        # the first second after opening, which would otherwise poison grid0.
        image = None
        for _ in range(30):
            ok, image = camera.read()
            if not ok or image is None:
                raise RuntimeError('Phone camera unavailable')
            if cv2.mean(image)[0] > 2:
                break
            time.sleep(.08)
        if image is None:
            raise RuntimeError('Phone camera unavailable')
        h, w = image.shape[:2]
        if (w, h) != (640, 480):
            raise RuntimeError(
                f'Phone camera must provide 640x480, received {w}x{h}'
            )

        metadata = json.loads((folder / 'entry.json').read_bytes())
        crop_spec = os.environ.get('PERIDOT_CROP')
        if crop_spec:
            crop = parse_crop(crop_spec, w, h)
            crop_source = 'PERIDOT_CROP'
        else:
            crop = DEFAULT_CROP
            crop_source = 'peridot-fixed-placement'
        crop_x0, crop_y0, crop_x1, crop_y1 = crop
        (folder / 'camera.json').write_text(
            json.dumps({
                'frame_size': [w, h],
                'crop': list(crop),
                'crop_source': crop_source,
            }, indent=2),
            encoding='utf-8',
        )

        start = time.monotonic()
        for second in range(int(metadata.get('watchdog_max_seconds', 60)) + 16):
            if (folder / 'android-returned').exists():
                break
            while True:
                ok, image = camera.read()
                if not ok:
                    raise RuntimeError('Phone camera unavailable')
                if time.monotonic() - start >= second:
                    break
            h, w = image.shape[:2]
            cv2.imwrite(str(folder / f'full{second}.jpg'), image)
            crop_image = image[crop_y0:crop_y1, crop_x0:crop_x1]
            if not cv2.imwrite(str(folder / f'grid{second}.jpg'), crop_image):
                raise OSError('Cannot save camera frame')
    finally:
        camera.release()


if __name__ == '__main__':
    capture(Path(sys.argv[1]))
