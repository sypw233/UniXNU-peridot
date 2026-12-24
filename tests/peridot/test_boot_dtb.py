import importlib.util
from pathlib import Path
import tempfile
import tomllib
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts/apply-peridot-firmware.py"


def load_module():
    spec = importlib.util.spec_from_file_location("apply_peridot_firmware", SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class BootDtbTest(unittest.TestCase):
    def test_payload_skips_firmware_menu_for_temporary_boot(self):
        board = tomllib.loads((ROOT / "board.toml").read_text())
        self.assertEqual(board["payload"]["timeout"], 0)

    def test_bootimg_packs_the_firmware_tree(self):
        board = tomllib.loads((ROOT / "board.toml").read_text())
        dtb = board["bootimg"]["dtb"]
        self.assertEqual(dtb, "build/peridot/firmware.dtb")
        self.assertNotIn("hardware.dtb", dtb)

    def test_stage_rejects_an_unpinned_firmware_tree(self):
        module = load_module()
        with tempfile.TemporaryDirectory() as tmp:
            uefi = Path(tmp) / "uefi"
            (uefi / "Resources/DTBs").mkdir(parents=True)
            (uefi / "Resources/DTBs/peridot.dtb").write_bytes(b"\xd0\x0d\xfe\xed" + bytes(16))
            tree = Path(tmp) / "tree"
            (tree / "build").mkdir(parents=True)
            with self.assertRaises(SystemExit):
                module.stage_boot_dtb(uefi, tree)
            self.assertFalse((tree / module.BOOT_DTB_TARGET).exists())

    def test_stage_rejects_a_missing_firmware_tree(self):
        module = load_module()
        with tempfile.TemporaryDirectory() as tmp:
            uefi = Path(tmp) / "uefi"
            uefi.mkdir()
            tree = Path(tmp) / "tree"
            (tree / "build").mkdir(parents=True)
            with self.assertRaises(SystemExit):
                module.stage_boot_dtb(uefi, tree)


if __name__ == "__main__":
    unittest.main()
