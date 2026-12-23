import plistlib
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
from peridot_cpu import select_armcpu


def metadata(match='cpu', copies=1):
    cpu = dict(IOClass='AppleARMCPU', IOProviderClass='IOPlatformDevice', IONameMatch=match)
    ext = dict(CFBundleIdentifier='com.apple.driver.AppleARMPlatform',
               IOKitPersonalities={'AppleARMCPU': cpu, 'Other': dict(IONameMatch='cpu')})
    return plistlib.dumps({'_PrelinkInfoDictionary': [ext] * copies})


class CpuOwnerTest(unittest.TestCase):
    def test_unique_and_idempotent(self):
        original = metadata()
        result = select_armcpu(original)
        self.assertEqual(result, metadata('xpu'))
        self.assertEqual(len(result), len(original))
        self.assertEqual(sum(a != b for a, b in zip(result, original)), 1)
        self.assertEqual(select_armcpu(result), result)

    def test_reject_other_layouts(self):
        for xml in (metadata(copies=0), metadata(copies=2), metadata('cpu0'),
                    metadata().replace(b'IOPlatformDevice', b'OtherProvider')):
            with self.assertRaises(ValueError):
                select_armcpu(xml)


if __name__ == '__main__':
    unittest.main()
