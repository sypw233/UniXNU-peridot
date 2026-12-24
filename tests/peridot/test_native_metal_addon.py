import importlib.util
import struct
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "pack_native_metal_addon", ROOT / "scripts/pack-native-metal-addon.py"
)
ADDON = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ADDON)


class NativeMetalAddonTest(unittest.TestCase):
    def test_addon_roundtrip_preserves_modes_and_bytes(self):
        files = [
            ("addons/NativeAdrenoMetalV2.publish", 0o644, b"1\n"),
            ("addons/NativeAdrenoMetalV2.bundle/Info.plist", 0o644, b"plist"),
            ("addons/NativeAdrenoMetalV2.bundle/NativeAdrenoMetalV2", 0o755, b"\0" * 4096),
        ]
        blob = ADDON.pack_addon(files)
        self.assertEqual(blob[:8], b"NGPUADD2")
        self.assertEqual(ADDON.read_addon(blob), files)
        with self.assertRaises(ValueError):
            ADDON.read_addon(b"NOTADDON" + blob[8:])

    def test_owner_trust_preserves_official_modules_and_sorts_hashes(self):
        official = []
        for seed in (0x11, 0x22):
            hashes = sorted([bytes([seed]) * 20, bytes([seed + 1]) * 20])
            module = struct.pack("<I16sI", 2, bytes([seed]) * 16, len(hashes))
            module += b"".join(value + bytes([2, 0, 0, 0]) for value in hashes)
            official.append(module)
        plugin = bytes.fromhex("33" * 20)
        worker = bytes.fromhex("44" * 20)
        bundle = ADDON.build_owner_trust(official, [worker.hex(), plugin.hex(), worker.hex()])
        modules = ADDON.trust_modules(bundle)
        self.assertEqual(modules[:2], official)
        self.assertEqual(len(modules), 3)
        owner_hashes = ADDON.validate_trust_module(modules[2])
        self.assertEqual(owner_hashes, [plugin, worker])

    def test_im4p_payload_extracts_fourth_der_item(self):
        def der(tag, body):
            return bytes([tag, len(body)]) + body

        payload = der(0x30, b"".join((
            der(0x16, b"IM4P"),
            der(0x16, b"trst"),
            der(0x16, b"1.0"),
            der(0x04, b"payload"),
        )))
        self.assertEqual(ADDON.im4p_payload(payload), b"payload")


if __name__ == "__main__":
    unittest.main()
