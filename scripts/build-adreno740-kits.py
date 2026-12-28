#!/usr/bin/env python3
"""Add the peridot GMU/SMMU/PM4 kits and firmware planner objects to the NativeAdreno archive."""
import hashlib, json, os, subprocess, sys
from pathlib import Path
from kernel_target import TRIPLE, check_object
ROOT = Path(__file__).resolve().parents[1]
if os.environ.get('XNU_NATIVE_ADRENO', '0') != '1' and '--force' not in sys.argv[1:]:
    print('SKIP: NATIVE_ADRENO is off for this configuration')
    raise SystemExit(0)
subprocess.run([sys.executable, ROOT / 'scripts/prepare-peridot-gmu.py'], check=True)
for header in ('ShengGmuSource.h', 'ShengGmuVotesSource.h', 'ShengGmuCommandDbSource.h'):
    if not (ROOT / 'build/sheng-gmu' / header).is_file():
        sys.exit('build/sheng-gmu/%s is missing; run prepare-peridot-gmu.py first' % header)
c_recipe = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json').read_text().strip().rstrip(','))
cxx_recipe = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
out = ROOT / 'build/adreno740'
out.mkdir(parents=True, exist_ok=True)
sources = [ROOT / 'kits/Sm8635Platform' / name for name in
           ('ShengGmu.c', 'ShengGmuVotes.c', 'ShengGmuCommandDb.c')]
sources += [ROOT / 'kits/AdrenoFirmware' / name for name in
            ('AdrenoHfi.c', 'AdrenoHfiStartup.c', 'AdrenoHfiVotes.c', 'AdrenoFirmware.c')]
# The SMMU context/stream/live-table kit and the PM4 packet encoder the driver calls into.
sources += sorted(p for p in (ROOT / 'kits/ArmSmmu4K').glob('ArmSmmu4K*.c'))
sources += [ROOT / 'kits/AdrenoPM4/AdrenoPM4.c']
objects = []
sources += sorted(p for p in (ROOT / 'drivers/Adreno740').glob('NativeAdreno*.cpp')
                  if p.name not in ('NativeAdrenoClient.cpp', 'NativeAdrenoService.cpp', 'NativeAdrenoAccelerator.cpp'))
# NativeAdrenoAccelerator.cpp is built staged by build-native-adreno-accelerator.py (its initializer must not run at boot).
# NativeAdrenoService.cpp is the archive's NativeAdreno.o from build-arm-driver.py; start from that object only.
generated_headers = sorted((ROOT / 'build/sheng-gmu').glob('*.h'))
generated_headers += [ROOT / 'build/sheng-gpu-smmu/ShengGpuSmmuSource.h']
generated_identity = b'\0'.join(p.read_bytes() for p in generated_headers if p.is_file())
for source in sources:
    recipe = c_recipe if source.suffix == '.c' else cxx_recipe
    obj = out / (source.stem + ('.kit.o' if source.suffix == '.c' else '.o'))
    command, i = [], 0
    while i < len(recipe['arguments']):
        value = recipe['arguments'][i]
        if value == recipe['file']:
            command.append(str(source))
        elif value == '-o':
            command += ['-o', str(obj)]
            i += 1
        elif value in ('-MF', '-MJ'):
            i += 1
        elif value == '-Xclang' and recipe['arguments'][i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP'):
            command.append(value)
        i += 1
    command += ['-I', str(ROOT / 'kits/Sm8635Platform'), '-I', str(ROOT / 'kits/peridot'), '-I', str(ROOT / 'kits/AdrenoFirmware'),
                '-I', str(ROOT / 'build/sheng-gmu'), '-I', str(ROOT / 'kits/AdrenoPM4'), '-I', str(ROOT / 'kits/ArmSmmu4K'), '-I', str(ROOT / '.cache/xnu-work/osfmk'),
                '-I', str(ROOT / 'drivers/Adreno740'), '-Wall', '-Wextra', '-Werror',
                '-Wno-unused-parameter', '-Wno-incompatible-sysroot', '-Wno-c99-designator',
                '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
                '-Wno-unnecessary-virtual-specifier']
    stamp = out / (obj.name + '.stamp')
    identity = hashlib.sha256(
        source.read_bytes() + b'\0' + generated_identity + b'\0' + json.dumps(command).encode()
    ).hexdigest()
    if obj.is_file() and stamp.is_file() and stamp.read_text().strip() == identity:
        objects.append(obj)
        continue
    result = subprocess.run(command, cwd=recipe['directory'], capture_output=True, text=True)
    if result.returncode:
        stamp.unlink(missing_ok=True)
        sys.exit(str(source) + ':\n' + result.stderr[-2500:])
    stamp.write_text(identity + '\n')
    objects.append(obj)
# GMU, SQE and ZAP firmware as strong definitions over NativeAdrenoFirmwareDefaults.cpp's weak empty
# ones. The bytes come from the ignored local copies and must match the pins recorded in
# scripts/data/peridot-gpu-inputs.json; nothing here enters Git. A missing file leaves the weak empty
# definition in place, so the GMU cold start refuses at runtime instead of the whole kernel failing
# to link. That is the normal CI state: the vendor firmware is private physical evidence.
inputs = json.loads((ROOT / 'scripts/data/peridot-gpu-inputs.json').read_text())
firmware = inputs['firmware']
local = ROOT / '.cache/firmware/peridot-gpu'
embedded = [('_native_adreno_firmware_image', 'gmu'),
            ('_native_adreno_sqe_firmware_image', 'sqe'),
            ('_native_adreno_zap_image', 'zap')]
# The D17AP collection's __DATA_CONST prefix cannot grow past a retained
# kext segment. Keep the read-only firmware in executable text instead; the
# kernel prelink can relocate it there without changing its read-only access.
assembly = ['.section __TEXT,__const']
present = 0
for label, role in embedded:
    pin = firmware[role]
    path = local / pin['name']
    if not path.is_file():
        print('WARN: %s is absent; %s keeps its weak empty definition' % (pin['name'], label))
        continue
    blob = path.read_bytes()
    if len(blob) != pin['bytes'] or hashlib.sha256(blob).hexdigest() != pin['sha256']:
        sys.exit('firmware %s does not match its recorded pin' % pin['name'])
    assembly += ['.p2align 12', '.globl ' + label, label + ':', '.incbin ' + json.dumps(str(path)), label + '_end:',
                 '.p2align 3', '.globl ' + label + '_size', label + '_size:', '.quad ' + label + '_end-' + label]
    present += 1
if present:
    (out / 'firmware.S').write_text('\n'.join(assembly) + '\n')
    subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-Wno-incompatible-sysroot',
                    '-c', out / 'firmware.S', '-o', out / 'firmware.o'], check=True)
    check_object((out / 'firmware.o').read_bytes(), 'GMU firmware')
    objects.append(out / 'firmware.o')
    # Put the strong firmware definitions before the weak empty defaults so
    # the archive index resolves every firmware image to the embedded bytes.
    objects.remove(out / 'firmware.o')
    objects.insert(0, out / 'firmware.o')
archive = out / 'libAdreno740.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, *objects], check=True)
defined = subprocess.run(['xcrun', 'llvm-nm', '-g', archive],
                         capture_output=True, text=True).stdout
missing = [s for s in ('_ShengGmuColdStart', '_ShengGmuBuildStartup',
                       '_ShengGmuCommandDbInputs', '_AdrenoFirmwarePlanGmu',
                       '_ArmSmmu4KAttachStreams', '_ArmSmmu4KBindMmio', '_AdrenoPM4Type7',
                       '_NativeAdrenoGmuContextBringup')
           if (' T ' + s) not in defined and (' S ' + s) not in defined]
if missing:
    sys.exit('Required kit definitions absent: ' + ', '.join(missing))
print('PASS: %d kit objects archived with all eight required definitions present'
      % len(objects))
