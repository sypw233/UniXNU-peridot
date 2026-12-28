#!/usr/bin/env python3
"""Build the PNG overlay for the default iOS 17 iPhone wallpaper (iOS 27 peridot OS set).

Usage: make-iphone-wallpaper-overlay.py COLLECTION_WALLPAPERS_DIR OUTPUT_DIR

The sealed animation (Background + Floating) references HEIC images, which
ImageIO cannot decode without a hardware HEVC decoder.  This mirrors
make-wallpaper-overlay.py (iPadOS 17 profile) for every 7565.iOS_17-* bundle in
the iPhone collection: main.caml is rewritten to PNG files in the animation
root, Floating images wider than 1000 px are scaled to a third, Background
images are reduced from 1700x1300 to 850x650 (smooth gradients show no loss at
the 406x904 logical / 3x display and this keeps the boot payload small).  The output directory is rooted at the
collection directory, ready to be packed as /private/var/ngpu/wallpaper and
bindfs-unioned over /Library/Wallpaper/Collections/iOS_17~iphone.wallpaperCollection.
"""
import re
import sys
from pathlib import Path

from PIL import Image
import pillow_heif

pillow_heif.register_heif_opener()


def png_name(name: str) -> str:
    return name.replace(" ", "-")


def convert_animation(ca: Path, out: Path) -> None:
    out.mkdir(parents=True)
    for name in ("index.xml", "assetManifest.caml"):
        (out / name).write_bytes((ca / name).read_bytes())
    text = (ca / "main.caml").read_text()
    for heic in sorted((ca / "assets").glob("*.HEIC")):
        stem = heic.stem
        png = png_name(stem) + ".png"
        encoded = stem.replace(" ", "%20")
        text = text.replace(f'"/assets/{encoded}.HEIC"', f'"/{png}"')
        text = text.replace(f'"assets/{encoded}.HEIC"', f'"{png}"')
        # Some references omit the assets prefix or leading slash.
        text = text.replace(f'"/{encoded}.HEIC"', f'"/{png}"')
        text = text.replace(f'"{encoded}.HEIC"', f'"{png}"')
        with Image.open(heic) as image:
            if "Floating" in ca.name and image.width > 1000:
                target = (max(1, image.width // 3), max(1, image.height // 3))
                image = image.resize(target, Image.Resampling.LANCZOS)
            elif "Background" in ca.name and image.width > 850:
                target = (max(1, image.width // 2), max(1, image.height // 2))
                image = image.resize(target, Image.Resampling.LANCZOS)
            if image.mode not in ("RGB", "RGBA"):
                image = image.convert("RGBA")
            image.save(out / png, format="PNG", optimize=True)
    leftover = re.findall(r'"[^"]*\.HEIC"', text)
    if leftover:
        raise SystemExit(f"{ca}: main.caml still points at HEIC: {sorted(set(leftover))}")
    (out / "main.caml").write_text(text)


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    source = Path(sys.argv[1])
    output = Path(sys.argv[2])
    if output.exists():
        raise SystemExit("Refuse to overwrite " + str(output))
    bundles = sorted(source.glob("7565.iOS_17-*@3x~iphone.wallpaper"))
    if not bundles:
        raise SystemExit("No 7565 iPhone wallpaper bundles under " + str(source))
    for bundle in bundles:
        for ca in sorted(bundle.glob("*.ca")):
            rel = ca.relative_to(source)
            convert_animation(ca, output / rel)
            print(rel)


if __name__ == "__main__":
    main()