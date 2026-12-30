#!/usr/bin/env python3
"""Bind the owned GOP backend to the original IOMobileFramebufferLegacy of the peridot iOS 27 fileset."""
import hashlib
import json
import os
import shutil
import struct
from pathlib import Path
import subprocess
import sys

from kernel_target import ARCH, IOS_VERSION, TRIPLE
from peridot_donor import current_donor, fixture_path

if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27':
    raise SystemExit('This Legacy display builder only supports arm64e iOS 27.')

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
DONOR = current_donor()
ABI_PATH = fixture_path('legacy_display')
abi = json.loads(ABI_PATH.read_text())
slide = int(abi['collection_slide'], 16)
# XnuPrelink maps original V57AP collection addresses (0xfffffe...) into the
# canonical kernel layout by adding collection_slide, yielding 0xfffffff....
CANONICAL_KERNEL_BASE = 0xfffffff000000000
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
BASE_SLOTS = int(abi.get('base_slots', 168))
caller_diversity = {
    int(slot): int(state['diversity'], 16)
    for slot, state in abi.get('caller_diversity', {}).items()
}
for slot, diversity in caller_diversity.items():
    if slots[slot][1] != diversity:
        raise SystemExit(
            f'Slot {slot} callable diversity {slots[slot][1]:#x} does not match caller {diversity:#x}')
D, R = abi['display'], abi['request']


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def llvm_tool(name):
    candidates = [shutil.which(name), shutil.which(name + '-18'),
                  '/opt/homebrew/opt/llvm/bin/' + name]
    for candidate in candidates:
        if candidate and Path(candidate).is_file():
            return Path(candidate)
    raise SystemExit(f'Required LLVM tool not found: {name}')


def discriminator(name):
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79,
                 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1,
         0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask
            v[1] = rotl(v[1], 13) ^ v[0]
            v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask
            v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask
            v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask
            v[1] = rotl(v[1], 17) ^ v[2]
            v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m
        rounds(2)
        v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b
    rounds(2)
    v[0] ^= b
    v[2] ^= 0xff
    rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


PROTOTYPES = {
    'isMainDisplay': 'bool isMainDisplay()', 'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
    'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
    'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)', 'startHardware': 'bool startHardware()',
    'kickSwapQueue': 'void kickSwapQueue()', 'completeCurrentSwap': 'void completeCurrentSwap()',
    'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
    'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
    'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
    'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
    'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
    'create_default_fb_surface': 'void create_default_fb_surface()'}
by_slot = {slot: name for name, slot in abi['methods'].items()}
pure = {i for i, (t, _) in enumerate(slots) if t == slots[214][0]}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original peridot iOS 27 (24A446) {DONOR} class, generated from {ABI_PATH.name}.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *activeSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['current']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  const OriginalLegacySwapRequest *next=nullptr;
  if(!request)return nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+{R['next']},sizeof(next));
  return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE_SLOTS, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')


def macho(data):
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
entries = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', raw, sec['fileoff'] + offset)[0]
                    entries[sec['va'] + offset] = (symbols[bits & 0xffffff][0], word)
compiled = [entries.get(vtable + 16 + i * 8) for i in range(len(slots))]
require(all(compiled) and vtable + 16 + len(slots) * 8 not in entries, f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
if 'family_text' in abi:
    family = range(*((int(x, 16) + slide) & ((1 << 64) - 1) for x in abi['family_text']))
else:
    family = range(0xfffffff009a79ff0, 0xfffffff009a79ff0 + 0x23230)
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE_SLOTS and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

asm = OUT / 'original-bindings.S'
DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    if name in DATA:
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        if slide:
            # V57AP uses the mainline prelink adapter path: emit a BTI/B stub to
            # an absolute `.original` target so XnuPrelink recomputes the branch
            # after native text is placed.
            addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
        else:
            # D17AP baseline keeps the non-executed offset word following the
            # fail-closed veneer.
            offset = va - CANONICAL_KERNEL_BASE
            require(0 <= offset < 2**32, f'Unexpected kext target for {name}')
            text += f'.globl {name}\n{name}:\n bti c\n brk #1\n .long {offset:#x}\n'
# Optional planar-surface weak imports are part of the D17AP export fixture
# but absent from the V57AP fixture; supply harmless absent-hook stubs so the
# arm64e auth-pointer bind resolves without an external definition.
for optional_hook in (
        '_native_legacy_surface_plane_offset',
        '_native_legacy_surface_plane_stride',
        '_native_legacy_surface_plane_width',
        '_native_legacy_surface_plane_height',
        '_native_legacy_surface_plane_element',
        '_native_legacy_surface_plane_size'):
    if optional_hook not in bindings:
        text += f'.globl {optional_hook}\n{optional_hook}:\n bti c\n mov x0, #0\n ret\n'
asm.write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm, '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
objcopy = llvm_tool('llvm-objcopy')
late = OUT / 'NativeLegacyDisplay.late.o'
run([objcopy, '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

r = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], r['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == r['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
            '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion', '-I', str(ROOT / '.cache/xnu-work/osfmk'), *extra]
    stamp = dst.with_suffix(dst.suffix + '.stamp')
    identity = hashlib.sha256(src.read_bytes() + bytes([0]) + json.dumps(cmd).encode() + bytes([0]) + str(dst).encode()).hexdigest()
    if dst.is_file() and stamp.is_file() and stamp.read_text().strip() == identity:
        compile_cpp.cached = getattr(compile_cpp, 'cached', 0) + 1
        return True
    run(cmd, cwd=r['directory'])
    stamp.write_text(identity + chr(10))
    compile_cpp.cached = getattr(compile_cpp, 'cached', 0)
    return False


compile_cpp.cached = 0
compile_cpp(ROOT / 'kits/peridot/LegacyDisplayProbe.cpp', OUT / 'LegacyDisplayProbe.o', ['-Os'])
compile_cpp(ROOT / 'kits/peridot/LegacyDisplaySupport27.cpp', OUT / 'LegacyDisplaySupport27.o',
            (['-Os', '-DPERIDOT_HAS_ADRENO=1'] if os.environ.get('XNU_NATIVE_ADRENO') == '1' else ['-Os']))
adreno_includes = [
    '-I', str(ROOT / ('drivers/Adreno735' if (ROOT / 'drivers/Adreno735').is_dir() else 'drivers/Adreno740')),
    '-I', str(ROOT / 'build/sheng-gmu'),
    '-I', str(ROOT / 'build/sheng-gpu-smmu'),
    '-I', str(ROOT / 'kits/Sm8635Platform'),
    '-I', str(ROOT / 'kits/peridot'),
    '-I', str(ROOT / 'kits/AdrenoFirmware'),
    '-I', str(ROOT / 'kits/AdrenoPM4'),
    '-I', str(ROOT / 'kits/ArmSmmu4K'),
]
compile_cpp(ROOT / 'kits/peridot/GpuMemoryPool.cpp', OUT / 'GpuMemoryPool.o', ['-Os', *adreno_includes])
compile_cpp(ROOT / 'kits/peridot/KernelAdapters.cpp', OUT / 'KernelAdapters.o', ['-Os', *adreno_includes])
compile_cpp(ROOT / 'kits/peridot/GpuLatencyStubs.cpp', OUT / 'GpuLatencyStubs.o', ['-Os', *adreno_includes])
compile_cpp(ROOT / 'kits/peridot/GpuPowerProbe.cpp', OUT / 'GpuPowerProbe.o', ['-Os', *adreno_includes])
compile_cpp(ROOT / 'kits/peridot/KeyStoreProbe.cpp', OUT / 'KeyStoreProbe.o', ['-Os'])
compile_cpp(ROOT / 'kits/peridot/HidInputProbe.cpp', OUT / 'HidInputProbe.o', ['-Os'])
compile_cpp(ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp', OUT / 'NativeKeyStoreEvents.o',
            ['-Os', '-I', str(ROOT / 'drivers/AppleKeyStoreState')])
aks_late = OUT / 'NativeKeyStoreEvents.late.o'
run([objcopy, '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp',
     OUT / 'NativeKeyStoreEvents.o', aks_late])

# Build NativeHidInput against the selected donor 24A446 IOHIDDevice ABI (segmented prelink veneers + PAC slots).
hid_abi_path = fixture_path('hid_device')
hid_abi = json.loads(hid_abi_path.read_text())
hid_slide = int(hid_abi.get('collection_slide', '0x0'), 16)
hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi['slots']]
hid_instance_size = int(hid_abi['instance_size'], 0) if isinstance(hid_abi['instance_size'], str) else int(hid_abi['instance_size'])
hid_header = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated from ''' + hid_abi_path.name + '''; opaque private storage only.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
enum IOHIDReportType {
 kIOHIDReportTypeInput = 0,
 kIOHIDReportTypeOutput,
 kIOHIDReportTypeFeature,
 kIOHIDReportTypeCount
};
class IOHIDDevice : public IOService {
 OSDeclareAbstractStructors(IOHIDDevice)
 unsigned char originalPrivate[0xd0-sizeof(IOService)];
public:
 using IOService::setProperty;
 IOReturn Dispatch(IORPC) override;
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 bool setProperty(const OSSymbol *,OSObject *) override;
 bool willTerminate(IOService *,IOOptionBits) override;
 IOReturn configureReport(IOReportChannelList *,IOReportConfigureAction,void *,void *) override;
 IOReturn updateReport(IOReportChannelList *,IOReportUpdateAction,void *,void *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 IOReturn message(UInt32,IOService *,void *) override;
 IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;
'''
hid_header = hid_header.replace('0xd0-sizeof(IOService)', f'{hid_instance_size:#x}-sizeof(IOService)')
for i in range(BASE_SLOTS, len(hid_slots)):
    if i == 171:
        hid_header += ' virtual OSString *newTransportString() const;\n'
    elif i == 173:
        hid_header += ' virtual OSString *newProductString() const;\n'
    elif i == 180:
        hid_header += ' virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const=0;\n'
    elif i == 181:
        hid_header += ' virtual IOReturn handleReport(IOMemoryDescriptor *,IOHIDReportType=kIOHIDReportTypeInput,IOOptionBits=0);\n'
    else:
        hid_header += f' virtual __attribute__((deprecated("Unclassified ABI"))) void opaque{i}();\n'
hid_header += f'}};\nstatic_assert(sizeof(IOHIDDevice)=={hid_instance_size},"Original IOHIDDevice instance size");\n'
(OUT / 'OriginalHidDeviceABI.h').write_text(hid_header)
hid_source = ROOT / 'drivers/ShengHidInput/NativeHidInput.cpp'
if not hid_source.is_file():
    # Device-owned snapshots such as ShengHidInput are not catalog components
    # linked into every schema-2 tree; read the source from the device repo.
    device = os.environ.get('UNIXNU_DEVICE')
    candidate = Path(device) / 'drivers/ShengHidInput/NativeHidInput.cpp' if device else None
    if candidate is None or not candidate.is_file():
        raise SystemExit('Missing ShengHidInput/NativeHidInput.cpp in tree and device repo')
    hid_source = candidate
hid_obj = OUT / 'NativeHidInput.o'
compile_cpp(hid_source, hid_obj,
            ['-Os', '-DNATIVE_HID_PERIDOT_ABI=1', '-I', str(OUT), '-Wno-deprecated-declarations', '-Wno-sign-compare'])
hid_raw = hid_obj.read_bytes()
hid_img = macho(hid_raw)
hid_st = next(p for c, p, _ in hid_img['commands'] if c == 2)
hid_sy, hid_count, hid_strings, _ = struct.unpack_from('<4I', hid_raw, hid_st + 8)
hid_syms = []
for i in range(hid_count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', hid_raw, hid_sy + i * 16)
    hid_syms.append((hid_raw[hid_strings + ix:hid_raw.index(b'\0', hid_strings + ix)].decode(), va, kind))
hid_vt = next(va for name, va, _ in hid_syms if name == '__ZTV14NativeHidInput')
hid_entries = {}
for segment in hid_img['segments']:
    for sec in segment['sections']:
        if sec['va'] <= hid_vt < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', hid_raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', hid_raw, ro + i * 8)
                if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                    word = struct.unpack_from('<Q', hid_raw, sec['fileoff'] + offset)[0]
                    hid_entries[sec['va'] + offset] = (hid_syms[bits & 0xffffff][0], word)
hid_compiled = [hid_entries.get(hid_vt + 16 + i * 8) for i in range(len(hid_slots))]
require(all(hid_compiled) and hid_vt + 16 + len(hid_slots) * 8 not in hid_entries, 'Exact 207-slot NativeHidInput vtable')
for i in (*range(168), 171, 173, 180, 181):
    name, word = hid_compiled[i]
    div = (word >> 32) & 0xffff
    require(div == hid_slots[i][1], f'HID slot {i} ({name}) diversity {div:#x} != original {hid_slots[i][1]:#x}')
if 'bindings' in hid_abi:
    hid_bindings = {n: (int(v, 16) + hid_slide) & ((1 << 64) - 1) for n, v in hid_abi['bindings'].items()}
else:
    hid_bindings = {
        '__ZN11IOHIDDeviceC2EPK11OSMetaClass': int(hid_abi['C2'], 16) + hid_slide,
        '__ZN11IOHIDDeviceD2Ev': int(hid_abi['D2'], 16) + hid_slide,
        '__ZN11IOHIDDevice10gMetaClassE': int(hid_abi['gMetaClass'], 16) + hid_slide,
        '__ZTV11IOHIDDevice': int(hid_abi['ztv'], 16) + hid_slide,
    }
for i, (name, _) in enumerate(hid_compiled):
    if '11IOHIDDevice' in name:
        target = (hid_slots[i][0] + hid_slide) & ((1 << 64) - 1)
        require(hid_bindings.get(name, target) == target, f'One IOHIDDevice address per name: {name}')
        hid_bindings[name] = target
hid_undef = {n for n, _, k in hid_syms if k == 1 and '11IOHIDDevice' in n}
require(hid_undef <= set(hid_bindings), 'Every IOHIDDevice import bound: ' + ', '.join(sorted(hid_undef - set(hid_bindings))))
hid_text, hid_addrs = '.text\n.p2align 2\n', ''
HID_DATA = {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'}
for name, va in sorted(hid_bindings.items()):
    if name in HID_DATA:
        hid_addrs += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        if hid_slide:
            hid_addrs += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            hid_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
        else:
            offset = va - CANONICAL_KERNEL_BASE
            require(0 <= offset < 2**32, f'Unexpected IOHIDDevice target for {name}')
            hid_text += f'.globl {name}\n{name}:\n bti c\n brk #1\n .long {offset:#x}\n'
(OUT / 'hid-original-bindings.S').write_text(hid_text)
(OUT / 'hid-original-addresses.S').write_text(hid_addrs)
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'hid-original-bindings.S', '-o', OUT / 'hid-original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'hid-original-addresses.S', '-o', OUT / 'hid-original-addresses.o'])
hid_late = OUT / 'NativeHidInput.late.o'
run([objcopy, '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeHidInput.cpp', hid_obj, hid_late])

print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = gop / 'NativeGOPPresenter.late.o'
run([objcopy, '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp',
     gop / 'NativeGOPPresenter.o', gop_late])
archive = OUT / 'libNativeLegacyDisplay.late.a'
archive_objects = [late, OUT / 'original-bindings.o', OUT / 'original-addresses.o',
     OUT / 'LegacyDisplayProbe.o', OUT / 'LegacyDisplaySupport27.o',
     OUT / 'GpuLatencyStubs.o', OUT / 'GpuPowerProbe.o', OUT / 'GpuMemoryPool.o',
     OUT / 'KernelAdapters.o', OUT / 'KeyStoreProbe.o', aks_late,
     OUT / 'HidInputProbe.o', hid_late, OUT / 'hid-original-bindings.o', OUT / 'hid-original-addresses.o',
     gop_late]
manifest = hashlib.sha256('\n'.join(f'{p.name}:{sha(p)}' for p in archive_objects).encode()).hexdigest()
manifest_path = OUT / 'archive-objects.sha256'
cpp_cached = getattr(compile_cpp, 'cached', 0)
if archive.is_file() and manifest_path.is_file() and manifest_path.read_text().strip() == manifest:
    print(f'Reusing unchanged archive {archive.name} ({cpp_cached} compile_cpp hits cached)')
else:
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, *archive_objects])
    manifest_path.write_text(manifest + chr(10))
    print(f'Archived {archive.name} ({cpp_cached} compile_cpp hits cached)')
sources = [ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp', ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
           ROOT / 'drivers/GopFramebuffer/NativeLatchGuard.h',
           ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp', ROOT / 'drivers/GopFramebuffer/NativeGOPWire.h',
           ROOT / 'drivers/GopFramebuffer/NativeHalfCodes.h', ABI_PATH,
           ROOT / 'kits/peridot/LegacyDisplayProbe.cpp', ROOT / 'kits/peridot/LegacyDisplaySupport27.cpp',
           ROOT / 'kits/peridot/GpuPowerProbe.cpp', ROOT / 'kits/peridot/GpuPowerBoard.h',
           ROOT / 'kits/peridot/GpuMemoryPool.cpp', ROOT / 'kits/peridot/KernelAdapters.cpp',
           ROOT / 'kits/peridot/GpuDcvsOpps.h',
           ROOT / 'kits/peridot/GpuLatencyStubs.cpp']
(OUT / 'build-report.json').write_text(json.dumps(dict(
    source_sha256={str(p.relative_to(ROOT)): sha(p) for p in sources}, generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    kernelcache_sha256=abi['kernelcache_sha256'], compiled_object_sha256=sha(obj), archive_sha256=sha(archive),
    bindings={n: hex(v) for n, v in bindings.items()}, virtual_entries=len(slots), owned_entries=owned,
    inherited_native_entries=native, segmented_imports=True, original_instructions_modified=False), indent=2) + '\n')
print(f'Built the owned Legacy backend on the peridot iOS 27 class: {len(owned)} owned, {len(native)} native, {len(bindings)} original bindings')
