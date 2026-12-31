import hashlib
import importlib.util
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


ADDON = load_module("pack_native_metal_addon", ROOT / "scripts/pack-native-metal-addon.py")
FIRMWARE = load_module("pack_iris_firmware_addon", ROOT / "scripts/pack-iris-firmware-addon.py")


def fake_firmware(size=64):
    return b"\x7fELF\x01\x01\x01" + bytes(size - 7)


class IrisFirmwareAddonTest(unittest.TestCase):
    def test_pinned_firmware_constants(self):
        self.assertEqual(FIRMWARE.FIRMWARE_NAME, "firmware/vpu30_2v.mbn")
        self.assertEqual(FIRMWARE.FIRMWARE_BYTES, 2331336)
        self.assertEqual(
            FIRMWARE.FIRMWARE_SHA256,
            "6eea23c7c5e93be08b5b4032c86c5893d4992aabd50143ef7d48d6a169c0ae4a",
        )

    def test_stage_firmware_appends_entry_and_preserves_base_entries(self):
        base_files = [
            ("addons/NativeAdrenoMetalV2.publish", 0o644, b"1\n"),
            ("xpc/launchd.plist", 0o644, b"plist"),
        ]
        base = ADDON.pack_addon(base_files)
        firmware = fake_firmware()
        files, addon = FIRMWARE.stage_firmware(
            base,
            firmware,
            ADDON,
            expected_bytes=len(firmware),
            expected_sha256=hashlib.sha256(firmware).hexdigest(),
        )
        self.assertEqual(
            files,
            base_files + [("firmware/vpu30_2v.mbn", 0o644, firmware)],
        )
        self.assertEqual(ADDON.read_addon(addon), files)
        self.assertEqual(addon[:8], b"NGPUADD2")

    def test_stage_firmware_replaces_existing_firmware_entry(self):
        old = fake_firmware(48)
        new = fake_firmware(96)
        base_files = [
            ("addons/NativeAdrenoMetalV2.publish", 0o644, b"1\n"),
            ("firmware/vpu30_2v.mbn", 0o644, old),
            ("xpc/launchd.plist", 0o644, b"plist"),
        ]
        base = ADDON.pack_addon(base_files)
        files, addon = FIRMWARE.stage_firmware(
            base,
            new,
            ADDON,
            expected_bytes=len(new),
            expected_sha256=hashlib.sha256(new).hexdigest(),
        )
        self.assertEqual(
            files,
            [
                ("addons/NativeAdrenoMetalV2.publish", 0o644, b"1\n"),
                ("xpc/launchd.plist", 0o644, b"plist"),
                ("firmware/vpu30_2v.mbn", 0o644, new),
            ],
        )
        self.assertEqual(ADDON.read_addon(addon), files)

    def test_rejects_wrong_size_hash_and_non_elf(self):
        base = ADDON.pack_addon([("addons/NativeAdrenoMetalV2.publish", 0o644, b"1\n")])
        firmware = fake_firmware()
        with self.assertRaisesRegex(ValueError, "size"):
            FIRMWARE.stage_firmware(
                base, firmware[:-1], ADDON,
                expected_bytes=len(firmware),
                expected_sha256=hashlib.sha256(firmware).hexdigest(),
            )
        with self.assertRaisesRegex(ValueError, "sha256"):
            FIRMWARE.stage_firmware(
                base, firmware, ADDON,
                expected_bytes=len(firmware),
                expected_sha256="0" * 64,
            )
        not_elf = b"NOTELF" + bytes(len(firmware) - 6)
        with self.assertRaisesRegex(ValueError, "ELF32"):
            FIRMWARE.stage_firmware(
                base, not_elf, ADDON,
                expected_bytes=len(not_elf),
                expected_sha256=hashlib.sha256(not_elf).hexdigest(),
            )

    def test_cli_packs_pinned_firmware_into_existing_addon(self):
        firmware = fake_firmware(32)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            addon_path = root / "base.bin"
            firmware_path = root / "vpu30_2v.mbn"
            addon_path.write_bytes(ADDON.pack_addon([
                ("addons/NativeAdrenoMetalV2.publish", 0o644, b"1\n"),
                ("xpc/launchd.plist", 0o644, b"plist"),
            ]))
            firmware_path.write_bytes(firmware)
            original = (FIRMWARE.FIRMWARE_BYTES, FIRMWARE.FIRMWARE_SHA256)
            FIRMWARE.FIRMWARE_BYTES = len(firmware)
            FIRMWARE.FIRMWARE_SHA256 = hashlib.sha256(firmware).hexdigest()
            try:
                import sys
                argv = sys.argv
                sys.argv = [
                    "pack-iris-firmware-addon.py",
                    "--addon", str(addon_path),
                    "--firmware", str(firmware_path),
                    "--output-dir", str(root / "out"),
                ]
                try:
                    FIRMWARE.main()
                finally:
                    sys.argv = argv
            finally:
                FIRMWARE.FIRMWARE_BYTES, FIRMWARE.FIRMWARE_SHA256 = original
            out = root / "out" / "gpuaddon.bin"
            self.assertTrue(out.is_file())
            entries = ADDON.read_addon(out.read_bytes())
            self.assertEqual(entries[-1], ("firmware/vpu30_2v.mbn", 0o644, firmware))
            report = (root / "out" / "report.json").read_text()
            self.assertIn("firmware_sha256", report)
            self.assertIn("addon_growth_bytes", report)
            self.assertIn("firmware_zlib_bytes", report)
            self.assertNotIn("firmware_compressed_bytes", report)


if __name__ == "__main__":
    unittest.main()
