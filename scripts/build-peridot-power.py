#!/usr/bin/env python3
"""Compile the peridot EPSS provider for late registration with the 24A446 PMGR family."""
import json
from pathlib import Path
import runpy
import subprocess

from kernel_target import check_object, TRIPLE

root = Path(__file__).resolve().parents[1]
out = root / 'build/sheng-platform-power'
out.mkdir(parents=True, exist_ok=True)
record = root / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
cpp = json.loads(record.read_text().strip().rstrip(','))
source = root / 'kits/peridot/PeridotPower.cpp'
obj = out / 'PeridotPower.o'
late = out / 'PeridotPower.late.o'
compile_command = runpy.run_path(str(root / 'scripts/build-sheng-source-drivers.py'))['compile_command']
(out / 'PeridotPowerSlots.inc').write_text(''.join(
    f'    virtual void unavailable{i}() {{ unsupported({i}); }}\n' for i in range(177, 439)))
command = compile_command(cpp, source, obj, ['-I', str(out), '-I', str(root / '.cache/xnu-work/osfmk')],
                          ['-Wno-missing-designated-field-initializers'])
subprocess.run([s for s in command if not s.startswith('-fsanitize')], cwd=cpp['directory'], check=True)
check_object(obj.read_bytes(), source.name)
subprocess.run(['llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
                '--globalize-symbol=__GLOBAL__sub_I_PeridotPower.cpp', obj, late], check=True)
# These fail-stop veneers become direct branches to the retained kext only after
# its final position and the native segment addresses have been resolved.
asm = out / 'pmgr-imports.S'
asm.write_text('.text\n.p2align 2\n' + ''.join(f'.globl {name}\n{name}:\n bti c\n brk #1\n' for name in (
    '__ZN9ApplePMGRC2EPK11OSMetaClass', '__ZN9ApplePMGRD2Ev', '_peridot_pmgr_nub_create')))
imports = asm.with_suffix('.o')
subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-c', asm, '-o', imports], check=True)
archive = out / 'libShengPlatformPower.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, late, imports], check=True)
print(archive)
