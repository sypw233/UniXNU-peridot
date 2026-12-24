"""Check the independent init signal log and incremental build selection."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
try:
    from unixnu.config import parse_config
    from unixnu.kernel import xnu_env
except ModuleNotFoundError:
    parse_config = None
    xnu_env = None


@unittest.skipUnless(
    xnu_env is not None
    and (ROOT / 'profiles/os/ios-27.0.1-24A446/patches/xnu/series').is_file()
    and (ROOT / 'patches/xnu-12377/peridot-init-signal-log.patch').is_file(),
    'requires the assembled UniXNU tree with shared iOS 27 profile patches',
)
class InitSignalLogTest(unittest.TestCase):
    def test_config_enables_independent_flag(self):
        config = parse_config((ROOT / 'configs/peridot_defconfig').read_text())
        ctx = Mock(tree=ROOT)
        ctx.need_config.return_value = config
        self.assertEqual(xnu_env(ctx)['XNU_PERIDOT_INIT_SIGNAL_LOG'], '1')

    def test_patch_only_observes_init_signal(self):
        patch = (ROOT / 'patches/xnu-12377/peridot-init-signal-log.patch').read_text()
        added = '\n'.join(line[1:] for line in patch.splitlines()
                          if line.startswith('+') and not line.startswith('+++'))
        self.assertNotIn('XNU_BOOT_PROGRESS', added)
        self.assertIn('XNU_PERIDOT_INIT_SIGNAL_LOG', added)
        self.assertIn('if (p == initproc)', added)
        self.assertIn('peridot_init_signal_log', added)
        self.assertIn('__attribute__((weak_import))', added)
        for field in ('pc', 'lr', 'sp'):
            self.assertIn('get_saved_state_' + field + '(state)', added)
        self.assertNotRegex(added, r'\b(return|goto|panic|proc_exit|exception_return)\b')
        # RELEASE XNU builds with CONFIG_NO_PRINTF_STRINGS, so the format text
        # belongs to the BootLog archive helper the patch weakly imports.
        self.assertNotIn('[peridot-init-signal]', added)
        log = (ROOT / 'package/BootLog.c').read_text()
        self.assertIn('void peridot_init_signal_log(', log)
        self.assertIn('[peridot-init-signal] signal=%d proc=%s ns=%u code=0x%llx '
                      'flags=0x%x pc=0x%llx lr=0x%llx sp=0x%llx desc=%s\\n', log)

    def test_mode_switch_invalidates_only_signal_object_and_link_outputs(self):
        script = (ROOT / 'scripts/build-xnu-4k-baseline.sh').read_text()
        block = re.search(r"<<'PY_INIT_SIGNAL_MODE'\n(.*?)\nPY_INIT_SIGNAL_MODE",
                          script, re.S).group(1)
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            out = root / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
            signal = out / 'bsd/DEVELOPMENT/kern_sig.o'
            other = out / 'bsd/DEVELOPMENT/kern_exec.o'
            outputs = [out / ('mach.development.bcm2837.' + suffix)
                       for suffix in ('unstripped', 'unstripped.noctf')]
            signal.parent.mkdir(parents=True)
            other.write_bytes(b'keep')
            def run(mode):
                subprocess.run([sys.executable, '-c', block, mode], cwd=root, check=True)
            for mode in ('0', '1', '0'):
                signal.write_bytes(b'object')
                for path in outputs:
                    path.write_bytes(b'linked')
                run(mode)
                self.assertFalse(signal.exists())
                self.assertTrue(all(not p.exists() for p in outputs))
                self.assertEqual(other.read_bytes(), b'keep')
                signal.write_bytes(b'unchanged')
                run(mode)
                self.assertEqual(signal.read_bytes(), b'unchanged')

    def test_flag_is_validated_and_passed_to_compiler(self):
        script = (ROOT / 'scripts/build-xnu-4k-baseline.sh').read_text()
        self.assertIn('XNU_PERIDOT_INIT_SIGNAL_LOG must be 0 or 1', script)
        self.assertIn('-DXNU_PERIDOT_INIT_SIGNAL_LOG=$INIT_SIGNAL_LOG', script)
        series = ROOT / 'profiles/os/ios-27.0.1-24A446/patches/xnu/series'
        self.assertIn('peridot-init-signal-log.patch', series.read_text())


if __name__ == '__main__':
    unittest.main()
