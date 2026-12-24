import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
from peridot_build_gate import BuildGateError, validate_fileset_candidate


def make_plan(data=b'candidate', **updates):
    plan = {
        'candidate_written': True,
        'candidate_sha256': hashlib.sha256(data).hexdigest(),
        'candidate_bytes': len(data),
        'mapping_complete': True,
        'loadable': True,
        'runtime_qualified': True,
        'allow_missing': False,
        'missing': {},
        'stubbed': {},
        'statistics': {'closure_pointers_unmapped': 0},
    }
    plan.update(updates)
    return plan


class BuildGateTests(unittest.TestCase):
    def write_candidate(self, directory, data=b'candidate', **updates):
        image = Path(directory) / 'candidate.macho'
        image.write_bytes(data)
        return image, make_plan(data, **updates)

    def test_qualified_candidate_passes_default_gate(self):
        with tempfile.TemporaryDirectory() as directory:
            image, plan = self.write_candidate(directory)
            status = validate_fileset_candidate(image, plan)
        self.assertTrue(status['qualified'])
        self.assertFalse(status['experimental_unqualified'])
        self.assertFalse(status['unqualified_override'])
        self.assertEqual(status['gate_mode'], 'qualified')
        self.assertTrue(status['loadable'])
        self.assertTrue(status['runtime_qualified'])

    def test_unqualified_candidate_requires_explicit_diagnostic_opt_in(self):
        with tempfile.TemporaryDirectory() as directory:
            image, plan = self.write_candidate(
                directory,
                loadable=False,
                runtime_qualified=False,
            )
            with self.assertRaisesRegex(BuildGateError, 'loadable=false'):
                validate_fileset_candidate(image, plan)
            status = validate_fileset_candidate(image, plan, allow_unqualified=True)
        self.assertFalse(status['qualified'])
        self.assertTrue(status['experimental_unqualified'])
        self.assertTrue(status['unqualified_override'])
        self.assertFalse(status['loadable'])
        self.assertFalse(status['runtime_qualified'])
        self.assertEqual(status['gate_mode'], 'experimental-diagnostic')

    def test_stubbed_candidate_preserves_truthful_counts(self):
        with tempfile.TemporaryDirectory() as directory:
            image, plan = self.write_candidate(
                directory,
                allow_missing=True,
                loadable=False,
                runtime_qualified=False,
                stubbed={
                    'com.apple.driver.A': {'0x1000': 2, '0x2000': 1},
                    'com.apple.driver.B': {'0x3000': 4},
                },
            )
            with self.assertRaisesRegex(BuildGateError, 'stubbed references'):
                validate_fileset_candidate(image, plan)
            status = validate_fileset_candidate(image, plan, allow_unqualified=True)
        self.assertEqual(status['stubbed_modules'], 2)
        self.assertEqual(status['stubbed_targets'], 3)
        self.assertEqual(status['stubbed_references'], 7)
        self.assertTrue(status['allow_missing'])
        self.assertTrue(status['experimental_unqualified'])

    def test_rejects_stale_or_forged_reports(self):
        cases = [
            ('hash mismatch', {'candidate_sha256': '0' * 64}, 'SHA-256 mismatch'),
            ('size mismatch', {'candidate_bytes': 999}, 'size mismatch'),
            ('not written', {'candidate_written': False}, 'candidate_written=false'),
            ('forged complete mapping', {
                'missing': {'com.apple.driver.A': {'0x1000': 1}},
                'allow_missing': True,
                'loadable': False,
                'runtime_qualified': False,
                'statistics': {'closure_pointers_unmapped': 1},
            }, 'mapping_complete=True disagrees'),
            ('false incomplete mapping', {'mapping_complete': False}, 'mapping_complete=False disagrees'),
            ('missing without allow-missing', {
                'mapping_complete': False,
                'loadable': False,
                'runtime_qualified': False,
                'missing': {'com.apple.driver.A': {'0x1000': 2}},
                'statistics': {'closure_pointers_unmapped': 2},
            }, 'allow_missing=false'),
            ('loadable with missing', {
                'mapping_complete': False,
                'loadable': True,
                'runtime_qualified': False,
                'allow_missing': True,
                'missing': {'com.apple.driver.A': {'0x1000': 1}},
                'statistics': {'closure_pointers_unmapped': 1},
            }, 'loadable=true with incomplete mappings'),
            ('runtime without loadable', {
                'loadable': False,
                'runtime_qualified': True,
            }, 'runtime_qualified=true without'),
            ('runtime with stubs', {
                'allow_missing': True,
                'stubbed': {'com.apple.driver.A': {'0x1000': 1}},
            }, 'stubbed reference'),
            ('statistics mismatch', {
                'statistics': {'closure_pointers_unmapped': 3},
            }, 'closure_pointers_unmapped=3'),
            ('missing boolean', {'loadable': 'true'}, 'must be boolean'),
            ('missing field', {'runtime_qualified': None}, 'must be boolean'),
            ('bad target', {
                'stubbed': {'com.apple.driver.A': {'target': 1}},
            }, 'invalid target'),
            ('bad count', {
                'stubbed': {'com.apple.driver.A': {'0x1000': True}},
            }, 'positive integer count'),
            ('zero count', {
                'stubbed': {'com.apple.driver.A': {'0x1000': 0}},
            }, 'positive integer count'),
            ('allow-missing release mode', {'allow_missing': True}, 'allow_missing=true'),
        ]
        for name, updates, message in cases:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as directory:
                image, plan = self.write_candidate(directory, **updates)
                with self.assertRaisesRegex(BuildGateError, message):
                    validate_fileset_candidate(image, plan)

    def test_cli_requires_opt_in_and_writes_status(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            image, plan = self.write_candidate(
                directory,
                loadable=False,
                runtime_qualified=False,
            )
            report = directory / 'candidate.json'
            report.write_text(json.dumps(plan))
            output = directory / 'gate.json'
            command = [
                sys.executable,
                str(ROOT / 'scripts/peridot_build_gate.py'),
                str(image),
                str(report),
            ]
            refused = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(refused.returncode, 2)
            self.assertIn('refusing unqualified fileset candidate', refused.stderr)
            allowed = subprocess.run(
                command + ['--allow-unqualified', '--output', str(output)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(allowed.returncode, 0, allowed.stderr)
            status = json.loads(output.read_text())
        self.assertTrue(status['experimental_unqualified'])
        self.assertFalse(status['loadable'])
        self.assertFalse(status['runtime_qualified'])

    def test_entry_builder_and_scripts_use_gate_and_propagate_real_state(self):
        entry = (ROOT / 'scripts/build-peridot-entry.py').read_text()
        media = (ROOT / 'scripts/build-peridot-media.sh').read_text()
        wsl = (ROOT / 'scripts/build-peridot-wsl.sh').read_text()
        for expected in (
            'validate_fileset_candidate(',
            '--allow-unqualified-fileset',
            "kernel_loadable=gate['loadable']",
            "kernel_runtime_qualified=gate['runtime_qualified']",
            "kernel_mapping_complete=gate['mapping_complete']",
            "experimental_unqualified=gate['experimental_unqualified']",
            "build_gate_mode=gate['gate_mode']",
        ):
            self.assertIn(expected, entry)
        self.assertNotIn("kernel_loadable=plan['loadable']", entry)
        self.assertIn('--allow-unqualified-fileset', media)
        self.assertIn('scripts/peridot_build_gate.py', wsl)
        self.assertIn('--allow-unqualified', wsl)
        self.assertIn('peridot-build-gate.json', wsl)


if __name__ == '__main__':
    unittest.main()
