#!/usr/bin/env python3
"""Put boot-progress probes into a COPY of the source XNU kernel (never the original).

There is no serial console on the device and the kernel cannot draw before its
own video console exists, so the early boot stages are reported by side
channels. The stage code lives in the zero padding after the kernel entry
(_start is one `b`) and displaced instructions are re-executed there:

  stage 1 (kernel entry, MMU off)       blue bar, then continues
  stage 2 (just before the MMU is on)   magenta bar, then continues
  stage 3 (right after the MMU is on)   waits --reset-delay seconds, then PSCI
                                        SYSTEM_RESET. A reboot by itself after
                                        that time shows the CPU got through the
                                        MMU enable; the frame buffer is not
                                        mapped by then, so time is the signal.
  panic screen (--panic-screen)         panic() and its common panic funnel draw
                                        their format string on the
                                        kernel's own frame buffer mapping and
                                        stops (scripts/xnu-panic-screen.c).
                                        --no-reset leaves out stages 3 and 4.
  stage 4 (--reset-after SYMBOL)        the same wait and reset, but placed after
                                        the call to SYMBOL in --in FUNCTION (the
                                        Nth call, --occurrence). It replaces
                                        stage 3, so one run asks one question:
                                        did the kernel get past that call?

The bars are the 1/16th bands of the frame buffer below the green one that
DarwinBoot paints (band index = stage). Each patch site is checked against its
expected original instruction first, and the tool refuses a kernel that does
not match. Offsets are specific to the kernel built by build-xnu-4k-baseline.sh.
"""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ENTRY_VA = 0xFFFFFFF00B9D0488        # LC_UNIXTHREAD pc, `b start_first_cpu`
START_FIRST_CPU = 0xFFFFFFF00B9D205C
MMU_ENABLE_VA = 0xFFFFFFF00B9D2330   # msr SCTLR_EL1, x0
AFTER_MMU_VA = 0xFFFFFFF00B9D2350    # mov x0, #0x300000
PANIC_VA = 0xFFFFFFF00BF69B04      # _panic
VINFO_VA = 0xFFFFFFF00C0A2970      # _vinfo
PANIC_CAVE_END = 0xFFFFFFF00B9D0FF0
CAVE_SIZE = 0x60
CAVES = {1: 0xFFFFFFF00B9D0500, 2: 0xFFFFFFF00B9D0560, 3: 0xFFFFFFF00B9D05C0, 4: 0xFFFFFFF00B9D0620}
TIMEBASE = 19200000


def watchdog_constants(source):
    """Read the watchdog limits from peridot-timer.S so metadata cannot drift."""
    values = {}
    for name in ('IDLE', 'ABSOLUTE', 'RESET_GRACE'):
        match = re.search(
            rf'^\s*\.equ\s+WATCHDOG_{name}_SECONDS,\s*(\d+)\s*$',
            source,
            re.M,
        )
        if not match:
            raise SystemExit(f'Missing WATCHDOG_{name}_SECONDS in timer source')
        values[name] = int(match.group(1))
    if not (0 < values['IDLE'] <= values['ABSOLUTE']):
        raise SystemExit('Invalid watchdog idle/absolute limits')
    return values

PAINT = """
  ldr x1, [{args}, #0x28]
  ldr x2, [{args}, #0x38]
  ldr x3, [{args}, #0x48]
  mul x2, x2, x3
  lsr x2, x2, #4
  bic x2, x2, #7
  mov x4, #{band}
  mul x5, x2, x4
  add x1, x1, x5
  movz w6, #{lo}
  movk w6, #{hi}, lsl #16
1:
  stp w6, w6, [x1], #8
  subs x2, x2, #8
  b.hi 1b
  dsb sy
"""

SOURCES = {
    1: ".text\n.global _start\n_start:\n" + PAINT.format(args='x0', band=1, lo='0x00FF', hi='0xFF00') + "  b target\n",
    2: ".text\n.global _start\n_start:\n" + PAINT.format(args='x20', band=2, lo='0x00FF', hi='0xFFFF')
       + "  msr SCTLR_EL1, x0\n  isb\n  b target\n",
    3: """.text
.global _start
_start:
  mov x0, #0x300000
  mrs x1, cntpct_el0
  ldr x2, ={ticks}
  add x2, x1, x2
1:
  isb
  mrs x1, cntpct_el0
  cmp x1, x2
  b.lo 1b
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
2:
  wfe
  b 2b
""" + ".ltorg\n",
    4: """.text
.global _start
_start:
  bl callee
  mrs x1, cntpct_el0
  ldr x2, ={ticks}
  add x2, x1, x2
1:
  isb
  mrs x1, cntpct_el0
  cmp x1, x2
  b.lo 1b
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
2:
  wfe
  b 2b
""" + ".ltorg\n",
}

RESET_BEFORE = """.text
.global _start
_start:
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
1:
  wfe
  b 1b
"""


def kernel_symbols(kernel):
    """Address -> name for the kernel's symbols, from llvm-nm."""
    nm = shutil.which('llvm-nm') or '/opt/homebrew/opt/llvm/bin/llvm-nm'
    table = {}
    for line in subprocess.run([nm, '-n', kernel], capture_output=True, text=True, check=True).stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            try:
                address = int(parts[0], 16)
            except ValueError:
                # llvm-nm prints a "Symbols:" heading for Mach-O filesets.
                # It is metadata, not a symbol row.
                continue
            table.setdefault(address, parts[2])
    return table


def function_range(symbols, name):
    """Start and end (next symbol) of a function by its symbol name."""
    starts = sorted(symbols)
    for start, symbol in symbols.items():
        if symbol == name:
            end = next(address for address in starts if address > start)
            for vmaddr, vmsize, _, filesize in SEGMENTS:
                if vmaddr <= start < vmaddr + min(vmsize, filesize):
                    end = min(end, vmaddr + min(vmsize, filesize))
                    break
            return start, end
    raise SystemExit(f'No symbol {name} in the kernel')


def call_sites(data, symbols, function, name):
    """Return the direct calls in address order before any probes are installed."""
    hits = []
    low, high = function_range(symbols, function)
    for va in range(low, high, 4):
        word = struct.unpack_from('<I', data, file_offset(va))[0]
        if word >> 26 == 0b100101:
            delta = word & 0x3FFFFFF
            delta -= (1 << 26) if delta & (1 << 25) else 0
            target = va + delta * 4
            if symbols.get(target) == name:
                hits.append((va, target))
    return hits


def find_call(data, symbols, function, name, occurrence):
    """The VA and target of the Nth `bl name` inside FUNCTION."""
    hits = call_sites(data, symbols, function, name)
    if len(hits) < occurrence:
        raise SystemExit(f'{function} has {len(hits)} call(s) to {name}, not {occurrence}')
    return hits[occurrence - 1]


def assemble_c(source, va, workdir, symbols):
    """Build a freestanding C file for VA; returns (bytes, load address of the first byte, address of panic_screen).

    The linker may start .text a little after VA (it keeps the ELF headers in front), so the
    load address is read back from the ELF and is what the caller must write the bytes to."""
    clang = shutil.which('clang') or '/opt/homebrew/opt/llvm/bin/clang'
    lld = shutil.which('ld.lld') or '/opt/homebrew/opt/llvm/bin/ld.lld'
    objcopy = shutil.which('llvm-objcopy') or '/opt/homebrew/opt/llvm/bin/llvm-objcopy'
    nm = shutil.which('llvm-nm') or '/opt/homebrew/opt/llvm/bin/llvm-nm'
    # UNIXNU_UEFI is the Mu-Silicium checkout when the unixnu driver runs this script.
    font_dir = Path(os.environ.get('UNIXNU_UEFI') or ROOT / 'uefi-sheng') / 'Silicon/Silicium/SiliciumPkg/Library/FrameBufferSerialPortLib'
    if not (font_dir / 'Font.h').is_file():
        raise SystemExit('Panic screen requires Mu-Silicium FrameBufferSerialPortLib/Font.h; '
                         'set --uefi PATH or [build] uefi in unixnu.local.toml '
                         '(UNIXNU_UEFI for direct script calls)')
    obj, elf, binary = (workdir / name for name in ('panic.o', 'panic.elf', 'panic.bin'))
    definitions = []
    for macro, name, width in (('MAX_MEM', '_max_mem', 8),
                               ('PAGE_TOTAL', '_vm_page_pages', 4),
                               ('PAGE_FREE', '_vm_page_free_count', 4)):
        address = symbols.get(name)
        if address is None or address % width or not any(
                base <= address and address + width <= base + size
                for base, size, _, _ in SEGMENTS):
            raise SystemExit(f'Missing or invalid diagnostic symbol {name}')
        definitions.append(f'-D{macro}={address:#x}UL')
    # Optional: the board's banner buffer for the panic message (kits/sheng/BootProgress.c); kernels without it get 0 (no copy).
    text = symbols.get('_boot_progress_panic_text')
    if text is not None:
        if not any(base <= text and text + 256 <= base + size for base, size, _, _ in SEGMENTS):
            raise SystemExit('Invalid _boot_progress_panic_text')
        definitions.append(f'-DPANIC_TEXT={text:#x}UL')
    subprocess.run([clang, '--target=aarch64-none-elf', '-ffreestanding', '-fno-builtin', '-fno-stack-protector',
                    '-mgeneral-regs-only', '-fno-pic', '-mcmodel=tiny', '-Oz', f'-DVINFO={VINFO_VA:#x}UL',
                    *definitions, f'-I{font_dir}', '-c', source, '-o', obj], check=True)
    script = workdir / 'panic.ld'
    script.write_text('SECTIONS { . = %#x; .text : { *(.text.a_entry) *(.text.a_common) *(.text*) *(.rodata*) } /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.ARM.*) } }\n' % va)
    size = shutil.which('llvm-size')
    if size:
        sizes = subprocess.run([size, '--format=berkeley', obj], capture_output=True, text=True, check=True).stdout.splitlines()[-1].split()
        writable = int(sizes[1]) or int(sizes[2])
    else:
        # The bundled Linux toolchain does not ship llvm-size.  llvm-objdump
        # still exposes section sizes, which is enough for this invariant.
        objdump = shutil.which('llvm-objdump')
        if not objdump:
            raise SystemExit('llvm-objdump is required')
        writable = 0
        for line in subprocess.run([objdump, '-h', obj], capture_output=True, text=True, check=True).stdout.splitlines():
            parts = line.split()
            if len(parts) >= 3 and parts[1] in ('.data', '.bss', '.tdata', '.tbss'):
                writable |= int(parts[2], 16)
    if writable:
        # The code runs from the kernel's read-only text: a global would fault on its first store.
        raise SystemExit(f'{source.name} has writable data; use the stack')
    subprocess.run([lld, '-T', script, '-e', 'panic_screen', obj, '-o', elf], check=True)
    # Only .text: a plain binary dump would start at the ELF headers kept in front of it.
    subprocess.run([objcopy, '-O', 'binary', '-j', '.text', elf, binary], check=True)
    readelf = shutil.which('llvm-readelf')
    if not readelf:
        # llvm-objdump's section table has the load address in the VMA column.
        objdump = shutil.which('llvm-objdump')
        if not objdump:
            raise SystemExit('llvm-objdump is required')
        output = subprocess.run([objdump, '-h', elf], capture_output=True, text=True, check=True).stdout
        load = None
        for line in output.splitlines():
            parts = line.split()
            if len(parts) >= 4 and parts[1] == '.text':
                load = int(parts[3], 16)
                break
        if load is None or load < va:
            raise SystemExit('Cannot find where the linker put .text')
    else:
        # llvm-readelf is available on macOS toolchains.
        pass
    if readelf:
        load = None
        for line in subprocess.run([readelf, '-S', elf], capture_output=True, text=True, check=True).stdout.splitlines():
            parts = line.replace('[', ' ').replace(']', ' ').split()
            if len(parts) >= 4 and parts[1] == '.text':
                load = int(parts[3], 16)
        if load is None or load < va:
            raise SystemExit('Cannot find where the linker put .text')
    entry = None
    for line in subprocess.run([nm, elf], capture_output=True, text=True, check=True).stdout.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == 'panic_screen':
            entry = int(parts[0], 16)
    if entry != load:
        raise SystemExit(f'panic_screen at {entry:#x} is not the first byte {load:#x}')
    return binary.read_bytes(), load, entry


def panic_common_entry(workdir, code, load):
    """Resolve the real alternate entry and verify its distinct argument ABI."""
    nm = shutil.which('llvm-nm') or '/opt/homebrew/opt/llvm/bin/llvm-nm'
    names = {parts[2]: int(parts[0], 16)
             for line in subprocess.check_output([nm, workdir / 'panic.elf'], text=True).splitlines()
             if len(parts := line.split()) == 3}
    entry = names.get('panic_screen_common')
    main = names.get('panic_screen_main')
    if entry is None or main is None or not load <= entry <= load + len(code) - 8:
        raise SystemExit('Common panic renderer entry is missing or out of bounds')
    at = entry - load
    if code[at:at + 8] != struct.pack('<II', 0xf9400021, branch(entry + 4, main)):
        raise SystemExit('Common panic entry does not dereference the Darwin va_list pointer and branch to the renderer')
    return entry


ROOT = Path(__file__).resolve().parents[1]


SEGMENTS = []   # (vmaddr, vmsize, fileoff, filesize) of the kernel being patched
SEGMENT_NAMES = {}


def load_segments(data):
    """Read the Mach-O segment table; the file layout differs between kernel builds."""
    magic, _, _, _, ncmds = struct.unpack_from('<IiiII', data, 0)
    if magic != 0xFEEDFACF:
        raise SystemExit('Not a 64-bit Mach-O')
    offset = 32
    SEGMENTS.clear()
    SEGMENT_NAMES.clear()
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, offset)
        if cmd == 0x19:
            raw_name, vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<16sQQQQ', data, offset + 8)
            if filesize:
                SEGMENTS.append((vmaddr, vmsize, fileoff, filesize))
                SEGMENT_NAMES[vmaddr] = raw_name.split(b'\0', 1)[0].decode('ascii', 'replace')
        offset += size


def unixthread_pc(data):
    """LC_UNIXTHREAD entry pc (arm64 thread state: flavor, count, x0..x28, fp, lr, sp, pc)."""
    offset = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        cmd, size = struct.unpack_from('<II', data, offset)
        if cmd == 0x5:
            return struct.unpack_from('<Q', data, offset + 16 + 32 * 8)[0]
        offset += size
    raise SystemExit('No LC_UNIXTHREAD in kernel')


def rebase(kernel, data, symbols=None):
    """The probe sites are fixed offsets from the entry; shift them for another kernel build.

    _panic and _vinfo come from the symbol table when the kernel has one (the plain source
    kernel does); the retained candidate layout is the unshifted case.
    """
    global ENTRY_VA, START_FIRST_CPU, MMU_ENABLE_VA, AFTER_MMU_VA, PANIC_VA, VINFO_VA, PANIC_CAVE_END, CAVES
    delta = unixthread_pc(data) - ENTRY_VA
    if delta:
        ENTRY_VA += delta
        START_FIRST_CPU += delta
        MMU_ENABLE_VA += delta
        AFTER_MMU_VA += delta
        PANIC_CAVE_END += delta
        CAVES = {stage: va + delta for stage, va in CAVES.items()}
        PANIC_VA += delta
        VINFO_VA += delta
    if symbols is None:
        symbols = kernel_symbols(kernel)
    names = {name: va for va, name in symbols.items()}
    if '_start_first_cpu' in names:
        START_FIRST_CPU = names['_start_first_cpu']
        # Native bootstrap table-capacity checks can grow before SCTLR setup.
        # Locate the unique instruction sequence in this bounded entry body;
        # do not assume a constant offset from the Mach-O entry point.
        matches = []
        for va in range(START_FIRST_CPU, START_FIRST_CPU + 0x1000, 4):
            def instruction(at):
                return struct.unpack_from('<I', data, file_offset(at))[0]
            if instruction(va) != 0xD5181000 or instruction(va + 4) != 0xD5033FDF:
                continue
            # The loader-return build includes a stage 5 checkpoint before CPACR.
            offsets = [0x20]
            if (instruction(va + 8) == 0xB5000295 and
                    instruction(va + 0x18) == 0xF100155F and
                    instruction(va + 0x6C) == 0x54000001):
                offsets.append(0x70)
            for offset in offsets:
                if (instruction(va + offset) == 0xD2A00600 and
                        instruction(va + offset + 4) == 0xD5181040):
                    matches.append((va, va + offset))
        if len(matches) != 1:
            raise SystemExit('Require one verified SCTLR/ISB/CPACR entry sequence')
        MMU_ENABLE_VA, AFTER_MMU_VA = matches[0]
    if '_panic' in names and ('_vinfo' in names or '_boot_progress_panic_vinfo' in names):
        PANIC_VA = names['_panic']
        # _vinfo is the live struct vc_info populated by the kernel console.
        # The similarly shaped boot_progress_panic_vinfo object is private
        # diagnostic storage and can remain all-zero unless BootProgress
        # explicitly initializes it. Keep it only as a compatibility fallback
        # for older probe builds that do not export _vinfo.
        VINFO_VA = names['_vinfo'] if '_vinfo' in names else names['_boot_progress_panic_vinfo']
    return names


def file_offset(va):
    for vmaddr, vmsize, fileoff, filesize in SEGMENTS:
        if vmaddr <= va < vmaddr + min(vmsize, filesize):
            return fileoff + (va - vmaddr)
    raise SystemExit(f'{va:#x} is not in a file-backed segment of this kernel')


def data_scratch(data, size, alignment=0x100):
    """Find zero-filled writable storage in the candidate kernel's __DATA segment.

    RELEASE fileset kernels do not retain the DEVELOPMENT-only
    ``_boot_progress_ext`` symbol.  Diagnostic wrappers still need a private
    page for saved-state and process records, so allocate it from a file-backed
    zero run that is part of the candidate's writable __DATA layout.
    """
    if size <= 0:
        raise SystemExit('Diagnostic scratch size must be positive')
    for vmaddr, vmsize, fileoff, filesize in SEGMENTS:
        if SEGMENT_NAMES.get(vmaddr) != '__DATA':
            continue
        blob = bytes(data[fileoff:fileoff + filesize])
        start = None
        for index in range(len(blob) + 1):
            zero = index < len(blob) and blob[index] == 0
            if zero and start is None:
                start = index
                continue
            if zero:
                continue
            if start is not None:
                end = index
                aligned = (vmaddr + start + alignment - 1) & ~(alignment - 1)
                if aligned + size <= vmaddr + end:
                    offset = fileoff + (aligned - vmaddr)
                    if not any(data[offset:offset + size]):
                        return aligned
                start = None
    raise SystemExit(f'No {size:#x}-byte zero-filled scratch area in candidate __DATA')


def data_backed(va, size):
    """Return whether a range is file-backed inside the candidate __DATA."""
    return any(
        SEGMENT_NAMES.get(vmaddr) in ('__DATA', '__NATIVE_DATA') and
        vmaddr <= va and va + size <= vmaddr + min(vmsize, filesize)
        for vmaddr, vmsize, _, filesize in SEGMENTS
    )


def find_exec_zero_cave(data, minimum, start, limit=None, alignment=16):
    """Find unassigned executable padding without depending on a fixed cave VA.

    Linkers leave alignment padding inside __TEXT_EXEC. Earlier diagnostics
    used the end of one cave as a permanent next-cave address, which collided
    with stage 4 as soon as another wrapper was added. Restrict allocation to
    a file-backed executable segment and verify every byte is zero before
    returning the aligned virtual address.
    """
    minimum = max(int(minimum), 4)
    needle = b'\0' * minimum
    for vmaddr, vmsize, fileoff, filesize in SEGMENTS:
        if SEGMENT_NAMES.get(vmaddr) != '__TEXT_EXEC':
            continue
        segment_end = vmaddr + min(vmsize, filesize)
        lo = max(start, vmaddr)
        hi = segment_end if limit is None else min(limit, segment_end)
        if lo + minimum > hi:
            continue
        lo = (lo + alignment - 1) & ~(alignment - 1)
        blob_start = fileoff + (lo - vmaddr)
        blob = bytes(data[blob_start:fileoff + (hi - vmaddr)])
        pos = blob.find(needle)
        while pos >= 0:
            candidate = lo + pos
            aligned = (candidate + alignment - 1) & ~(alignment - 1)
            shift = aligned - candidate
            if aligned + minimum <= hi and shift + minimum <= len(blob) - pos:
                off = blob_start + pos + shift
                if not any(data[off:off + minimum]):
                    return aligned
            pos = blob.find(needle, pos + 1)
    bound = 'the executable segment end' if limit is None else f'{limit:#x}'
    raise SystemExit(
        f'No {minimum:#x}-byte aligned zero cave in __TEXT_EXEC after '
        f'{start:#x} before {bound}')


def branch(from_va, to_va):
    delta = (to_va - from_va) // 4
    if (to_va - from_va) % 4 or not -(1 << 25) <= delta < (1 << 25):
        raise SystemExit('Branch out of range')
    return 0x14000000 | (delta & 0x3FFFFFF)


def verify_hidden_progress_grid(code, renderer):
    # show_grid publishes the watchdog word and saves x1 before branching.
    # Match the register restore at park, including the final ret.
    show = code.find(struct.pack('<II', 0xb81f4020, 0xaa0103e5))
    park = code.find(struct.pack('<I', 0xa9467bec), show + 8)
    if (show < 0 or park < 0 or code[park+28:park+32] != struct.pack('<I', 0xd65f03c0)
            or code[show+8:show+12] != struct.pack('<I', branch(show+8, park))):
        raise SystemExit('NO_DISPLAY_GRID did not bypass the progress renderer')
    print(f'NO_DISPLAY_GRID show_grid {renderer+show:#x} -> park {renderer+park:#x}')


def add_progress_grid(data, symbols, base, console, tmp, no_display_grid=False):
    calls = [('_bsd_init', '_' + name) for name in (
        'kauth_init', 'native_source_storage_start', 'IOFindBSDRoot',
        'vfs_mountroot', 'native_owner_root_accepted_checkpoint', 'bsd_utaskbootstrap')]
    # The root-acceptance checkpoint is a DEVELOPMENT-only bring-up hook. A
    # RELEASE fileset can reach the same transition without retaining that
    # symbol, so leave this optional marker out when neither the candidate nor
    # the release reference exports it.
    if '_native_owner_root_accepted_checkpoint' not in symbols.values():
        calls = [pair for pair in calls if pair[1] != '_native_owner_root_accepted_checkpoint']
    if '_sheng_pmgr_run' in symbols.values():
        calls.insert(1, ('_bsd_init', '_sheng_pmgr_run'))
        # Follow the first userspace task beyond bsd_init. These are pre-call
        # markers, so reaching load_init_program alone does not prove exec.
        calls.extend([('_bsdinit_task', '_load_init_program'),
                      ('_load_init_program', '_native_owner_cache_checkpoint'),
                      ('_load_init_program', '_native_ram_block_volume_seed'),
                      ('_load_init_program', '_mount'),
                      ('_load_init_program', '_load_init_program_at_path'),
                      ('_load_init_program_at_path', '___mac_execve'),
                      # Once mac_execve is entered, mark the major exec
                      # transitions so a stall inside policy or image
                      # activation is distinguishable from a failed call.
                      ('___mac_execve', '_exec_activate_image'),
                      ('___mac_execve', '_process_signature'),
                      ('___mac_execve', '_task_clear_return_wait'),
                      ])
    else:
        calls.append(('_load_init_program_at_path', '___mac_execve'))
    optional_markers = {
        '_native_owner_root_accepted_checkpoint',
        '_native_owner_cache_checkpoint',
        '_native_ram_block_volume_seed',
    }
    available = set(symbols.values())
    calls = [
        pair for pair in calls
        if pair[1] not in optional_markers or pair[1] in available
    ]
    # Keep syscall results and control-flow observations in one frame.
    event_calls = [
                      ('_shared_region_check_np', '_vm_shared_region_start_address'),
                      ('_shared_region_check_np', '_vm_shared_region_update_task'),
                      ('_shared_region_check_np', '_copyout'),
                      ('_shared_region_map_and_slide_2_np', '_shared_region_copyin'),
                      ('_vm_shared_region_map_file', '_vm_shared_region_map_file_setup'),
                      ('_vm_shared_region_map_file', '_vm_shared_region_slide'),
                      ('_vm_shared_region_map_file', '_vm_shared_region_map_file_final'),
                      ('_vm_shared_region_map_file', '_vm_map_seal'),
                      ('_posix_spawn', '_IS_64BIT_PROCESS')]
    sites = []
    for caller, name in calls:
        if caller not in available or name not in available:
            print(f'progress marker skipped: missing symbol {caller} or {name}')
            continue
        hits = call_sites(data, symbols, caller, name)
        if not hits:
            print(f'progress marker skipped: no call from {caller} to {name}')
            continue
        # SystemOS and Data use different mount sites. The first init path
        # may be a debug-only branch, so cover every fallback as well.
        if name not in ('_mount', '_load_init_program_at_path', '_task_terminate_internal', '_task_clear_return_wait'):
            hits = hits[:1]
        sites.extend((site, target, name) for site, target in hits)
    for caller, name in event_calls:
        hits = call_sites(data, symbols, caller, name)
        if not hits:
            raise SystemExit(f'No progress call from {caller} to {name}')
        sites.append((hits[0][0], hits[0][1], name))
    renderer = base + 16 * len(sites)
    events = [(0x0b400000, 'init_exec_zero')]
    events.extend(((site + 4) & 0xffffffff, caller + '_before' + name)
                  for (caller, name), (site, _, _) in zip(event_calls, sites[-len(event_calls):]))
    events.append((0x0b4ffffc, 'diagnostic_reserved'))
    if len(events) != 11:
        raise SystemExit('Unexpected v4 progress event count')
    reset = next(site + 4 for site, _, name in sites if name == '_kauth_init') & 0xffffffff
    source = f'#define PROGRESS_GRID 1\n#define EVENT_COUNT {len(events)}\n'
    if no_display_grid:
        source = '#define NO_DISPLAY_GRID 1\n' + source
    [(syscall, prepare)] = call_sites(data, symbols, '_unix_syscall', '_arm_prepare_syscall_return')
    # uthread is x2, errno is w3. Check the clearing store for syscall_code.
    if (struct.unpack_from('<4I', data, file_offset(syscall - 16)) !=
            (0xaa1603e0, 0xaa1403e1, 0xaa1303e2, 0xaa1903e3) or
            struct.unpack_from('<I', data, file_offset(syscall + 16))[0] != 0x7900967f):
        raise SystemExit('Unexpected syscall return ABI')
    source += (ROOT / 'scripts/peridot-caller.S').read_text()
    source += f'\nreset_marker: .word {reset:#x}\nevent_table:\n'
    for index, (marker, name) in enumerate(events):
        source += f'  .word {marker:#x}\n'
        print(f'event {index} {name}')
    for index, name in enumerate(('check_294_ENOMEM', 'map_536_return', 'spawn_244_return'), 11):
        print(f'event {index} {name}')
    source += f'syscall_marker: .word {(syscall+4) & 0xffffffff:#x}\n'
    code = assemble(source, renderer, {'vinfo': console}, tmp)
    if no_display_grid:
        verify_hidden_progress_grid(code, renderer)
    start = file_offset(base)
    end = renderer + len(code)
    if (not code or end > PANIC_CAVE_END or file_offset(end - 1) != start + end - base - 1
            or any(data[start:start + end - base])):
        raise SystemExit('No space for progress grid')
    data[file_offset(renderer):file_offset(renderer)+len(code)] = code
    for index, (site, target, name) in enumerate(sites):
        stub = base + index * 16
        # BL veneer; save frame/LR, BL renderer, restore frame/LR, tail-call original.
        struct.pack_into('<4I', data, file_offset(stub), 0xa9bf7bfd,
                         branch(stub+4, renderer) | 0x80000000, 0xa8c17bfd, branch(stub+12, target))
        struct.pack_into('<I', data, file_offset(site), branch(site, stub) | 0x80000000)
        print(f'progress {site+4:#x} before {name}')
    # Only the init loader has this call in profiles that retain the loader
    # helper. Its arguments fit in registers and x0 is the integer result.
    # RELEASE filesets can inline that helper, in which case the surrounding
    # progress markers remain valid and the result wrapper is omitted.
    exec_sites = [(s, t) for s, t, name in sites if name == '___mac_execve']
    extra_end = end
    if exec_sites:
        [(site, target)] = exec_sites
        after = (end + 15) & ~15
        wrapper = assemble('''.text
.global _start
_start:
  stp x29, x30, [sp, #-32]!
  mov x29, sp
  bl render
  bl exec_init
  movz w9, #0x0b40, lsl #16
  bfi w9, w0, #2, #16
  stp x0, x9, [sp, #-16]!
  bl render
  ldp x0, x9, [sp], #16
  ldp x29, x30, [sp], #32
  ret
''', after, {'render': renderer, 'exec_init': target}, tmp)
        start = file_offset(after)
        if after + len(wrapper) > PANIC_CAVE_END or any(data[start:start+len(wrapper)]):
            raise SystemExit('No space for exec result grid')
        data[start:start+len(wrapper)] = wrapper
        struct.pack_into('<I', data, file_offset(site), branch(site, after) | 0x80000000)
        print(f'init exec result grid {site:#x}')
        extra_end = after + len(wrapper)
    trace = (extra_end + 15) & ~15
    if trace + 16 > PANIC_CAVE_END or any(data[file_offset(trace):file_offset(trace)+16]):
        raise SystemExit('No space for syscall grid')
    struct.pack_into('<4I', data, file_offset(trace), 0xa9bf7bfd,
                     branch(trace+4, renderer) | 0x80000000, 0xa8c17bfd, branch(trace+12, prepare))
    struct.pack_into('<I', data, file_offset(syscall), branch(syscall, trace) | 0x80000000)
    print(f'syscall result grid {syscall:#x}')
    return trace + 16


def add_mac_notify_grid(data, symbols, base, console, tmp, hold=False):
    """Draw each MAC vnode notify callback target, then execute or hold."""
    start, end = function_range(symbols, '_mac_vnode_notify_open')
    sites = [va for va in range(start, end, 4)
             if struct.unpack_from('<I', data, file_offset(va))[0] == 0xd73f0b31]
    if len(sites) != 2:
        raise SystemExit(f'Expected two MAC vnode notify callbacks, found {len(sites)}')
    stub_size = 24
    renderer = base + stub_size * len(sites)
    source = '#define PROGRESS_GRID 1\n#define CALLBACK_GRID 1\n' + (ROOT / 'scripts/peridot-caller.S').read_text()
    code = assemble(source, renderer, {'vinfo': console}, tmp)
    start_offset = file_offset(base)
    end = renderer + len(code)
    if (not code or end > PANIC_CAVE_END or
            file_offset(end - 1) != start_offset + end - base - 1 or
            any(data[start_offset:start_offset + end - base])):
        raise SystemExit('No space for MAC notify callback grid')
    data[file_offset(renderer):file_offset(renderer) + len(code)] = code
    for index, site in enumerate(sites):
        stub = base + index * stub_size
        original = struct.unpack_from('<I', data, file_offset(site))[0]
        tail = branch(stub + 16, stub + 16) if hold else branch(stub + 16, site + 4)
        struct.pack_into('<5I', data, file_offset(stub),
                         0xa9bf7bfd,
                         branch(stub + 4, renderer) | 0x80000000,
                         0xa8c17bfd,
                         original if not hold else 0xd503201f,
                         tail)
        struct.pack_into('<I', data, file_offset(site), branch(site, stub) | 0x80000000)
        print(f'MAC notify callback grid {site:#x} -> {stub:#x}')
    return (renderer + len(code) + 15) & ~15


def find_amfi_vtable_callback(data):
    """Find the 24A446 AMFI wrapper that dispatches one authenticated vtable call."""
    # This wrapper is shared by the AMFI paths reached while loading init.  Keep
    # the match instruction-based so the diagnostic does not depend on a
    # stripped symbol name.
    pattern = (
        0xf9400010,  # ldr x16, [x0]
        0xaa0003f1,  # mov x17, x0
        0xf2ee7b71,  # movk x17, #0x73db, lsl #48
        0xdac11a30,  # autda x16, x17
        0xf8430e08,  # ldr x8, [x16, #0x30]!
        0xf2edbdb0,  # movk x16, #0x6ded, lsl #48
        0xd73f0910,  # blraa x8, x16
    )
    # The wrapper used by the first AMFI exec path is retained at this
    # 24A446 address in the fileset. Other AMFI helpers use the same C++ shape
    # with different PAC discriminators and are intentionally left untouched.
    wrapper = 0xfffffff008e8fffc
    sequence = wrapper + 0x10
    try:
        words = struct.unpack_from('<7I', data, file_offset(sequence))
    except (IndexError, ValueError) as exc:
        raise SystemExit('AMFI vtable wrapper is not file-backed') from exc
    if words != pattern:
        raise SystemExit(f'Unexpected AMFI vtable wrapper bytes at {sequence:#x}')
    return sequence + 6 * 4, wrapper


def add_amfi_vtable_grid(data, base, console, tmp, hold=False):
    """Display the authenticated AMFI vtable target before invoking it."""
    site, wrapper = find_amfi_vtable_callback(data)
    stub_size = 32
    renderer = base + stub_size
    source = '#define PROGRESS_GRID 1\n#define CALLBACK_GRID 1\n' + (ROOT / 'scripts/peridot-caller.S').read_text()
    code = assemble(source, renderer, {'vinfo': console}, tmp)
    start_offset = file_offset(base)
    end = renderer + len(code)
    if (not code or end > PANIC_CAVE_END or
            file_offset(end - 1) != start_offset + end - base - 1 or
            any(data[start_offset:start_offset + end - base])):
        raise SystemExit('No space for AMFI vtable callback grid')
    data[file_offset(renderer):file_offset(renderer) + len(code)] = code
    stub = base
    original = struct.unpack_from('<I', data, file_offset(site))[0]
    tail = branch(stub + 20, stub + 20) if hold else original
    # Preserve the callback target and discriminator across the renderer, and
    # expose the low 32 bits through w25, which CALLBACK_GRID renders.
    struct.pack_into('<6I', data, file_offset(stub),
                     0xa9be47e8,                 # stp x8, x16, [sp, #-32]!
                     0x2a0803f9,                 # mov w25, w8
                     branch(stub + 8, renderer) | 0x94000000,
                     0xa8c247e8,                 # ldp x8, x16, [sp], #32
                     tail,
                     0xd503201f)
    struct.pack_into('<I', data, file_offset(site), branch(site, stub) | 0x80000000)
    print(f'AMFI vtable callback grid {wrapper:#x} -> target in x8, stub {stub:#x}')
    return (renderer + len(code) + 15) & ~15


def add_amfi_getter_grid(data, base, console, tmp, hold=False):
    """Display the field returned by the AMFI cs-object getter at exec time."""
    site = 0xfffffff008e8c52c
    expected = (0xd503245f, 0xf9404000, 0x14000000)
    words = struct.unpack_from('<3I', data, file_offset(site))
    if words[0] != expected[0] or words[1] != expected[1]:
        raise SystemExit(f'Unexpected AMFI getter bytes at {site:#x}')
    stub_size = 32
    renderer = base + stub_size
    source = '#define PROGRESS_GRID 1\n#define CALLBACK_GRID 1\n' + (ROOT / 'scripts/peridot-caller.S').read_text()
    code = assemble(source, renderer, {'vinfo': console}, tmp)
    start_offset = file_offset(base)
    end = renderer + len(code)
    if (not code or end > PANIC_CAVE_END or
            file_offset(end - 1) != start_offset + end - base - 1 or
            any(data[start_offset:start_offset + end - base])):
        raise SystemExit('No space for AMFI getter callback grid')
    data[file_offset(renderer):file_offset(renderer) + len(code)] = code
    stub = base
    struct.pack_into('<7I', data, file_offset(stub),
                     0xa9bf7bfd,                 # stp x29, x30, [sp, #-16]!
                     0xa9bf67e0,                 # stp x0, x25, [sp, #-16]!
                     0xb9408019,                 # ldr w25, [x0, #0x80]
                     branch(stub + 12, renderer) | 0x80000000,
                     0xa8c167e0,                 # ldp x0, x25, [sp], #16
                     0xa8c17bfd,                 # ldp x29, x30, [sp], #16
                     branch(stub + 24, site + 4))
    struct.pack_into('<I', data, file_offset(site), branch(site, stub))
    print(f'AMFI getter grid {site:#x} -> field +0x80, stub {stub:#x}')
    return (renderer + len(code) + 15) & ~15


def add_init_reason_grid(data, symbols, grid, base, tmp, fallback_range=None):
    """Read Darwin varargs at the fatal initproc SIGKILL call only."""
    fmt = b'unexpected SIGKILL of %s %s with reason -- namespace %d code 0x%llx description %.800s\0'
    hits = []
    for site, _ in call_sites(data, symbols, '_psignal_internal', '_panic'):
        words = struct.unpack_from('<6I', data, file_offset(site - 24))
        if words[:4] != (0xb940228b, 0xa901abe9, 0xa900afe8, 0xf90003f5):
            continue
        page, add = words[-2:]
        if page & 0x9f00001f != 0x90000000 or add & 0xffc003ff != 0x91000000:
            continue
        delta = ((page >> 5 & 0x7ffff) << 2) | (page >> 29 & 3)
        va = ((site-8) & ~4095) + ((delta ^ 0x100000)-0x100000)*4096 + (add >> 10 & 4095)
        offset = file_offset(va)
        if data[offset:offset+len(fmt)] == fmt:
            hits.append(site)
    if len(hits) != 1:
        print(f'initproc reason grid skipped: expected one verified call, found {len(hits)}')
        return base
    source = '''.text
.global _start
_start:
  ldr w1, [sp, #16]
  ldr x2, [sp, #24]
  movz w0, #0x0bc0, lsl #16
  bfi w0, w1, #16, #6
  bfi w0, w2, #2, #13
  lsr x2, x2, #13
  orr x2, x2, x1, lsr #6
  cmp x2, #0
  cset w2, ne
  bfi w0, w2, #15, #1
  b draw_reason
'''
    targets = {'draw_reason': grid + 20}
    code = assemble(source, base, targets, tmp)
    start = file_offset(base)
    if not code or struct.unpack_from('<I', data, file_offset(grid + 20))[0] != 0xd5034fdf:
        raise SystemExit('Unexpected init reason grid placement')
    placement = base
    end = base + len(code)
    if (end > PANIC_CAVE_END or file_offset(end - 1) != start + len(code) - 1
            or any(data[start:start + len(code)])):
        if fallback_range is None:
            raise SystemExit('Unexpected init reason grid placement')
        placement = find_exec_zero_cave(data, len(code), fallback_range[0], fallback_range[1])
        relocated = assemble(source, placement, targets, tmp)
        if len(relocated) != len(code):
            raise SystemExit('Init reason grid changed size after relocation')
        code = relocated
        start = file_offset(placement)
        end = base
        print(f'initproc reason grid relocated {base:#x} -> {placement:#x}')
    data[start:start + len(code)] = code
    struct.pack_into('<I', data, file_offset(hits[0]), branch(hits[0], placement))
    print(f'initproc reason grid {hits[0]:#x}')
    return (end + 15) & ~15


def add_user_records(data, symbols, diag, tmp):
    """Observe both 64-bit user exception paths, then tail-call the original triage."""
    [(site, target)] = call_sites(data, symbols, '_handle_pac_fail', '_exception_triage')
    start, _ = function_range(symbols, '_handle_pac_fail')
    if (site - start != 0x304 or
            struct.unpack_from('<II', data, file_offset(start + 0x40)) != (0xaa0003f3, 0xf9408400) or
            struct.unpack_from('<5I', data, file_offset(site - 20)) !=
            (0xb85bc3a8, 0xf81c83a8, 0xd10103a1, 0x52804020, 0x52800042)):
        raise SystemExit('Unexpected user exception report ABI')
    [(abort, triage)] = call_sites(data, symbols, '_handle_user_abort', '_exception_triage')
    first, _ = function_range(symbols, '_handle_user_abort')
    if (target != triage or struct.unpack_from('<I', data, file_offset(first + 0x30))[0] != 0xaa0003f5
            or struct.unpack_from('<I', data, file_offset(abort - 0x30))[0] != 0xf94086a1
            or struct.unpack_from('<II', data, file_offset(abort - 8)) != (0x910063e1, 0x52800042)):
        raise SystemExit('Unexpected user abort report ABI')
    # Stage 4 replaces stage 3 for --caller-data. Reuse only the unused 96 bytes.
    # SS64_* in the DEVELOPMENT build's assym.s already include the header.
    # boot_progress_ext[8][48] is zero-initialized, private to the peridot probes.
    base = CAVES[3]
    code = assemble('''.text
.global _start
_start:
  mov x9, x21
  ldr w10, [x1]
  mov w11, #1
  b record
pac_report:
  mov x9, x19
  ldr w10, [x1, #8]
  mov w11, #2
record:
  ldr w12, [x9]
  cmp w12, #0x15
  b.ne done
  adrp x12, record_data
  add x12, x12, :lo12:record_data
  ldr x13, [x9, #0x108] // PC
  ldr x14, [x9, #0x118] // FAR
  stp x13, x14, [x12]
  ldr x13, [x9, #0xf8]  // LR
  ldr w14, [x9, #0x120] // ESR
  str x13, [x12, #16]
  stp w14, w10, [x12, #24]
  str w11, [x12, #32]
done:
  b triage
''', base, {'triage': target, 'record_data': diag + 0x100}, tmp)
    off = file_offset(base)
    if (not code or len(code) > CAVE_SIZE or any(data[off:off+len(code)]) or
            struct.unpack_from('<I', code, 16)[0] != 0xaa1303e9 or
            struct.unpack_from('<I', code, len(code)-4)[0] != branch(base+len(code)-4, target)):
        raise SystemExit('Invalid exception record space or triage destination')
    data[off:off+len(code)] = code
    for address, entry in ((abort, base), (site, base + 16)):
        struct.pack_into('<I', data, file_offset(address), branch(address, entry) | 0x80000000)
    print(f'user exception record {site:#x}')
    print(f'user abort record {abort:#x}')
    print('indexed user record v2')
    return (base + len(code) + 15) & ~15


def loader_stub_slot(data):
    """Locate the Mach-O loader handoff record, including its runtime fields."""
    magic = b'XNULDRST'
    slots = []
    for vmaddr, vmsize, fileoff, filesize in SEGMENTS:
        if SEGMENT_NAMES.get(vmaddr) != '__TEXT_EXEC':
            continue
        end = fileoff + min(vmsize, filesize)
        offset = data.find(magic, fileoff, end)
        while offset != -1:
            if offset + 32 <= end and (offset - fileoff) % 8 == 0:
                slots.append((vmaddr + offset - fileoff, bytes(data[offset:offset + 32])))
            offset = data.find(magic, offset + len(magic), end)
    if len(slots) != 1 or any(slots[0][1][8:]):
        raise SystemExit('Expected one intact, unpopulated XNULDRST handoff record')
    return slots[0]


def add_sigabrt_records(data, symbols, diag, initproc, base, limit, tmp):
    """Capture the saved user state behind a fatal SIGABRT to initproc.

    The current init failure exits through the plain SIGABRT path rather than
    a data abort or a PAC exception.  Two entry wrappers preserve the original
    functions exactly and write one indexed record only for:

      * EXC_SOFTWARE / EXC_UNIX_ABORT converted to SIGABRT by ux_handler;
      * psignal_internal(..., SIGABRT, ...) targeting initproc.

    User state is read through get_user_regs() and delivered through the same
    page renderer as the existing exception records.  No signal, exception or
    security decision is changed.
    """
    by_name = {name: va for va, name in symbols.items()}
    required = ('_get_user_regs', '_handle_ux_exception', '_psignal_internal')
    missing = [name for name in required if name not in by_name]
    if missing:
        raise SystemExit(f'Missing SIGABRT diagnostic symbols: {missing}')

    ux_site = by_name['_handle_ux_exception']
    sig_site = by_name['_psignal_internal']
    current_thread = by_name.get('_current_thread') or by_name.get('_current_act')
    if current_thread is None:
        raise SystemExit('Missing current thread accessor for SIGABRT diagnostics')
    for name, site in (('_handle_ux_exception', ux_site),
                       ('_psignal_internal', sig_site)):
        if struct.unpack_from('<I', data, file_offset(site))[0] != 0xd503237f:
            raise SystemExit(f'Unexpected {name} prologue')

    # Both wrappers execute the displaced PACIBSP before branching back to
    # instruction +4.  The original signed LR is restored and SP is unchanged
    # at resume, so the untouched callee epilogue authenticates it as usual.
    # Use only the aligned zero padding after the loader handoff record.
    ux_base = find_exec_zero_cave(data, 0x100, base, limit)
    ux_code = assemble('''.text
.global _start
_start:
  .inst 0xd503237f
  cmp w1, #5
  b.ne resume_ux
  movz w8, #2
  movk w8, #1, lsl #16
  cmp w2, w8
  b.ne resume_ux
  sub sp, sp, #0x80
  stp x29, x30, [sp, #0x60]
  stp x0, x1, [sp]
  stp x2, x3, [sp, #0x10]
  bl get_user_regs
  mov x9, x0
  adrp x12, record_data
  add x12, x12, :lo12:record_data
  stp xzr, xzr, [x12]
  str xzr, [x12, #16]
  stp wzr, wzr, [x12, #24]
  mov w10, #4
  str w10, [x12, #32]
  cbz x9, done_ux
  ldr w10, [x9]
  cmp w10, #0x15
  b.ne done_ux
  ldr x13, [x9, #0x108]
  ldr x14, [x9, #0xf8]
  ldr x15, [x9, #0x100]
  str x13, [x12]
  str x14, [x12, #8]
  str x15, [x12, #16]
  mov w10, #4
  ldr w11, [sp, #0x10]
  orr w10, w10, w11, lsl #8
  ldr w11, [sp, #0x18]
  stp w10, w11, [x12, #24]
done_ux:
  ldp x2, x3, [sp, #0x10]
  ldp x0, x1, [sp]
  ldp x29, x30, [sp, #0x60]
  add sp, sp, #0x80
resume_ux:
  b resume_ux_target
''', ux_base, {'resume_ux_target': ux_site + 4,
            'get_user_regs': by_name['_get_user_regs'],
            'record_data': diag + 0x100}, tmp)
    ux_start = file_offset(ux_base)
    if not ux_code or ux_base + len(ux_code) > limit or any(data[ux_start:ux_start + len(ux_code)]):
        raise SystemExit(
            f'No room for ux SIGABRT diagnostic wrapper at {ux_base:#x}: '
            f'{len(ux_code) if ux_code else 0:#x} bytes')
    data[ux_start:ux_start + len(ux_code)] = ux_code
    struct.pack_into('<I', data, file_offset(ux_site), branch(ux_site, ux_base))

    sig_base = find_exec_zero_cave(data, 0x100, ux_base + len(ux_code), limit)
    sig_code = assemble('''.text
.global _start
_start:
  .inst 0xd503237f
  cmp w4, #6
  b.ne resume_sig
  // proc->p_pid is at +0x60 in this XNU build. Keep only launchd's signal
  // so another service cannot overwrite the indexed record while it is shown.
  cbz x0, resume_sig
  ldr w8, [x0, #0x60]
  cmp w8, #1
  b.ne resume_sig
  sub sp, sp, #0x80
  stp x29, x30, [sp, #0x60]
  stp x0, x1, [sp]
  stp x2, x3, [sp, #0x10]
  stp x4, x5, [sp, #0x20]
  ldr x0, [sp, #0x10]
  cbnz x0, have_thread
  bl current_thread
have_thread:
  bl get_user_regs
  mov x9, x0
  adrp x12, record_data
  add x12, x12, :lo12:record_data
  stp xzr, xzr, [x12]
  str xzr, [x12, #16]
  stp wzr, wzr, [x12, #24]
  mov w10, #3
  str w10, [x12, #32]
  cbz x9, done_sig
  ldr w10, [x9]
  cmp w10, #0x15
  b.ne done_sig
  ldr x13, [x9, #0x108]
  ldr x14, [x9, #0xf8]
  ldr x15, [x9, #0x100]
  str x13, [x12]
  str x14, [x12, #8]
  str x15, [x12, #16]
  ldr w10, [sp, #0x68]
  ldr w11, [x9, #0x88]
  stp w10, w11, [x12, #24]
  mov w10, #3
  str w10, [x12, #32]
done_sig:
  ldp x4, x5, [sp, #0x20]
  ldp x2, x3, [sp, #0x10]
  ldp x0, x1, [sp]
  ldp x29, x30, [sp, #0x60]
  add sp, sp, #0x80
resume_sig:
  b resume_sig_target
''', sig_base, {'resume_sig_target': sig_site + 4,
               'get_user_regs': by_name['_get_user_regs'],
               'current_thread': current_thread,
               'initproc': initproc,
               'record_data': diag + 0x100}, tmp)
    sig_start = file_offset(sig_base)
    end = sig_base + len(sig_code)
    if not sig_code or end > limit or any(data[sig_start:sig_start + len(sig_code)]):
        occupied = [i for i, value in enumerate(data[sig_start:sig_start + len(sig_code)]) if value]
        raise SystemExit(
            f'No room for psignal SIGABRT diagnostic wrapper: '
            f'base={sig_base:#x} bytes={len(sig_code)} end={end:#x} '
            f'limit={limit:#x} occupied={occupied[:16]}')
    data[sig_start:sig_start + len(sig_code)] = sig_code
    struct.pack_into('<I', data, file_offset(sig_site), branch(sig_site, sig_base))
    print(f'ux abort SIGABRT record {ux_site:#x} -> {ux_base:#x}')
    print(f'psignal SIGABRT record {sig_site:#x} -> {sig_base:#x}')
    return (end + 15) & ~15


EXIT_FORMATS = (
    b'%s -- no exit reason available -- (signal %d, exit status %d %s)\0',
    b'%s %s -- exit reason namespace %d subcode 0x%llx description: %.800s\0',
)

EXIT_ABI_LAYOUTS = (
    (
        {
            -112: 0xa90123f6,
            -108: 0xa90053f5,
            -96: 0x14000015,
            -60: 0xf943d669,
            -32: 0xa901afea,
            -28: 0xa900a7f5,
            -24: 0xf90003e8,
            -12: 0x52800000,
            -8: 0xd2800001,
            -4: 0x52840402,
        },
        (-104, -20),
    ),
    (
        {
            -112: 0xf268001f,
            -108: 0x9a880128,
            -104: 0xa90123f6,
            -100: 0xa90053f5,
            -88: 0x14000013,
            -60: 0xf268001f,
            -56: 0x9a880128,
            -52: 0xf943a269,
            -48: 0xf9400d2a,
            -44: 0xf100029f,
            -40: 0x9a9402eb,
            -36: 0xb9401529,
            -32: 0xa901afea,
            -28: 0xa900a7f5,
            -24: 0xf90003e8,
            -12: 0x52800000,
            -8: 0xd2800001,
            -4: 0x52840402,
        },
        (-96, -20),
    ),
)


def add_exit_log(data, names, grid, start, limit, tmp):
    """Persist the original Darwin variadic exit message before the fatal grid."""
    text = names.get('_boot_progress_panic_text')
    if text is None or not data_backed(text, 2048):
        raise SystemExit('Critical exit log needs the candidate-owned panic text buffer')
    targets = {'panic_text': text, 'draw_exit': grid + 20}
    for label, name in (('format_exit', '_vsnprintf'), ('flush_exit', '_boot_log_panic_flush')):
        callee = names.get(name)
        if callee is None or not any(
                SEGMENT_NAMES.get(va) == '__TEXT_EXEC' and va <= callee < va + min(size, backed)
                for va, size, _, backed in SEGMENTS):
            raise SystemExit(f'Critical exit log needs the linked {name} implementation')
        targets[label] = callee
    # x3 still holds panic_with_options' format. Darwin arm64 va_list is the
    # address of the original stack varargs. Save the two grid words across
    # C calls and leave the caller's stack-based arguments untouched.
    source = '''.text
.global _start
_start:
  msr daifset, #15
  mov x2, x3
  mov x3, sp
  stp x13, x14, [sp, #-16]!
  adrp x0, panic_text
  add x0, x0, :lo12:panic_text
  mov w1, #2048
  bl format_exit
  bl flush_exit
  ldp x13, x14, [sp], #16
  mov w0, w14
  mov w16, wzr
  b draw_exit
'''
    width = 13 * 4
    base = find_exec_zero_cave(data, width, start, limit)
    code = assemble(source, base, targets, tmp)
    if len(code) != width:
        raise SystemExit('Unexpected critical exit log wrapper size')
    for index, name, link in ((7, 'format_exit', True), (8, 'flush_exit', True), (12, 'draw_exit', False)):
        pc = base + 4 * index
        expected = branch(pc, targets[name]) | (0x80000000 if link else 0)
        if struct.unpack_from('<I', code, 4 * index)[0] != expected:
            raise SystemExit(f'Unexpected critical exit log branch to {name}')
    off = file_offset(base)
    data[off:off + width] = code
    print(f'critical exit log wrapper {base:#x} flush {targets["flush_exit"]:#x}')
    return base


def add_exit_grid(data, symbols, grid, base, tmp, log_wrapper=None):
    """Capture the two fatal proc_prepareexit vararg layouts."""
    base = (base + 15) & ~15
    hits = call_sites(data, symbols, '_proc_prepareexit', '_panic_with_options')
    if len(hits) != 1:
        print(f'critical exit grid skipped: expected one proc_prepareexit call, found {len(hits)}')
        return base
    site, _ = hits[0]
    layout = None
    first_mismatch = None
    for expected, format_deltas in EXIT_ABI_LAYOUTS:
        mismatch = None
        for delta, word in expected.items():
            if struct.unpack_from('<I', data, file_offset(site + delta))[0] != word:
                mismatch = site + delta
                break
        if mismatch is None:
            layout = format_deltas
            break
        if first_mismatch is None:
            first_mismatch = mismatch
    if layout is None:
        print(f'critical exit grid skipped: unexpected ABI at {first_mismatch:#x}')
        return base
    format_deltas = layout
    for delta, fmt in zip(format_deltas, EXIT_FORMATS):
        page, add = struct.unpack_from('<II', data, file_offset(site + delta))
        if page & 0x9f00001f != 0x90000003 or add & 0xffc003ff != 0x91000063:
            print('critical exit grid skipped: unexpected format pointer')
            return base
        imm = ((page >> 5 & 0x7ffff) << 2) | (page >> 29 & 3)
        va = ((site+delta) & ~4095) + ((imm ^ 0x100000)-0x100000)*4096 + (add >> 10 & 4095)
        if not data.startswith(fmt, file_offset(va)):
            print('critical exit grid skipped: unexpected format string')
            return base
    source = '''.text
.global _start
_start:
  // The prefix pointer is x21 for both formats. Pack the first three ASCII
  // characters and the low six PID bits into the existing compact page.
  // This keeps the fatal wrapper inside the exact 96-byte cave while leaving
  // the namespace/code page unchanged.
  ldr w8, [x21]
  mov w13, #0x60000000
  bfi w13, w8, #2, #7
  lsr w8, w8, #8
  bfi w13, w8, #9, #7
  lsr w8, w8, #8
  bfi w13, w8, #16, #7
  // _proc_getpid reads p_pid at proc+0x60. x19 is the exiting proc here;
  // keep the empty-prefix path allocation-free and within the 96-byte cave.
  ldr w8, [x19, #0x60]
  bfi w13, w8, #23, #6
  ldrb w8, [x3, #3]
  cmp w8, #37
  b.eq reason
  ldp x1, x2, [sp, #8]
  mov w0, #0x80000000
  b status
reason:
  ldp x1, x2, [sp, #16]
  mov w0, #0x90000000
status:
  bfi w0, w1, #20, #8
  bfi w0, w2, #2, #18
  mov w14, w0
  mov w16, wzr
  b draw_exit
'''
    targets = {'draw_exit': log_wrapper if log_wrapper is not None else grid + 20}
    code = assemble(source, base, targets, tmp)
    start = file_offset(base)
    if not code:
        raise SystemExit('Empty critical exit grid')
    end = base + len(code)
    placement = base
    if (end > PANIC_CAVE_END or file_offset(end - 1) != start + len(code) - 1
            or any(data[start:start + len(code)])):
        # Use padding between the entry instruction and the lock probe.
        # The four stage slots are still empty here and reserved for later.
        placement = find_exec_zero_cave(data, len(code), ENTRY_VA + 4, CAVES[1] - 0x10)
        relocated = assemble(source, placement, targets, tmp)
        if len(relocated) != len(code):
            raise SystemExit('Critical exit grid changed size after relocation')
        code = relocated
        start = file_offset(placement)
        end = base
        print(f'critical exit grid relocated {base:#x} -> {placement:#x}')
    if struct.unpack_from('<I', code, len(code) - 4)[0] != branch(
            placement + len(code) - 4, targets['draw_exit']):
        raise SystemExit('Critical exit grid does not branch to its checked target')
    data[start:start + len(code)] = code
    struct.pack_into('<I', data, file_offset(site), branch(site, placement))
    print(f'critical exit grid {site:#x}')
    if log_wrapper is not None:
        print(f'critical exit log installed {site:#x} grid {placement:#x}')
    print('critical exit pid format')
    return (end + 15) & ~15


def add_layout_grid(data, symbols, panic_va, grid, base, tmp):
    # Match the successful probe 10 panic by format, not its changing call index.
    fmt = (b'NATIVE_UFS root check\nuserdata first=%llx last=%llx\n'
           b'block0 magic %08x %08x ext4magic=%04x ext4blocks=%u\n'
           b'manifest status=%u windows=%u @%s:%d\0')
    hits = []
    low, high = function_range(symbols, '__ZN9NativeUfs5startEP9IOService')
    for site in range(low + 12, high, 4):
        page, add, store, call = struct.unpack_from('<4I', data, file_offset(site-12))
        if (page & 0x9f00001f != 0x90000000 or add & 0xffc003ff != 0x91000000
                or store != 0xa90027e8 or call != branch(site, panic_va) | 0x80000000):
            continue
        delta = ((page >> 5 & 0x7ffff) << 2) | (page >> 29 & 3)
        offset = file_offset(((site-12) & ~4095) + ((delta ^ 0x100000)-0x100000)*4096 + (add >> 10 & 4095))
        if data[offset:offset+len(fmt)] == fmt:
            hits.append(site)
    if len(hits) != 1:
        raise SystemExit('Expected one UFS layout result call')
    # Darwin variadic arguments occupy 8-byte stack slots. Compare both
    # endpoints with this unit's Android layout, omit block contents.
    code = assemble('''.text
.global _start
_start:
  movz w0, #0x086a, lsl #16
  ldp x1, x2, [sp]
  movz x3, #0x3000
  movk x3, #0x25, lsl #16
  cmp x1, x3
  cset w1, eq
  bfi w0, w1, #15, #1
  movz x3, #0x47fa
  movk x3, #0x3b1, lsl #16
  cmp x2, x3
  cset w2, eq
  bfi w0, w2, #14, #1
  ldp x1, x2, [sp, #48]
  bfi w0, w1, #8, #6
  bfi w0, w2, #2, #6
  b draw_layout
''', base, {'draw_layout': grid + 20}, tmp)
    start = file_offset(base)
    if (not code or len(code) > 80 or base + len(code) > PANIC_CAVE_END
            or any(data[start:start+len(code)]) or struct.unpack_from('<I', data, file_offset(grid+20))[0] != 0xd5034fdf):
        raise SystemExit('Unexpected layout grid placement')
    data[start:start+len(code)] = code
    struct.pack_into('<I', data, file_offset(hits[0]), branch(hits[0], base))
    print(f'UFS layout result at {hits[0]:#x}')


def add_ufs_grid(data, symbols, grid, base, tmp):
    # NativeUfs::inspect ends with a deliberate diagnostic panic. Encode its
    # existing read-only results before parking. Do not issue any MMIO here.
    site, _ = find_call(data, symbols, '__ZN9NativeUfs7inspectEv', '_panic', 2)
    reads = assemble('''.text
.global _start
_start:
  ldr w8, [x0]
  ldr w9, [x0, #8]
  ldr w12, [x0, #0x20]
  ldr w10, [x0, #0x30]
  ldr w11, [x0, #0x34]
  mov w13, #1
  ldr w14, [x0, #0x50]
''', site+4, {}, tmp)
    if data[file_offset(site+4):file_offset(site+4)+len(reads)] != reads:
        raise SystemExit('Unexpected NativeUfs register capture layout')
    code = assemble('''.text
.global _start
_start:
  movz w0, #0x0870, lsl #16
  bfi w0, w13, #19, #1
  bfi w0, w11, #18, #1
  bfi w0, w10, #10, #8
  ubfx w1, w9, #8, #4
  bfi w0, w1, #6, #4
  ubfx w1, w9, #4, #4
  bfi w0, w1, #2, #4
  b draw_ufs
''', base, {'draw_ufs': grid + 20}, tmp)
    start = file_offset(base)
    if (base + len(code) > PANIC_CAVE_END or any(data[start:start+len(code)])
            or struct.unpack_from('<I', data, file_offset(grid+20))[0] != 0xd5034fdf):
        raise SystemExit('Unexpected UFS grid placement')
    data[start:start+len(code)] = code
    struct.pack_into('<I', data, file_offset(site), branch(site, base))


def assemble(source, va, symbols, workdir):
    asm, obj, elf, binary = (workdir / name for name in ('cave.S', 'cave.o', 'cave.elf', 'cave.bin'))
    asm.write_text(source)
    clang = shutil.which('clang') or '/opt/homebrew/opt/llvm/bin/clang'
    lld = shutil.which('ld.lld') or '/opt/homebrew/opt/llvm/bin/ld.lld'
    objcopy = shutil.which('llvm-objcopy') or '/opt/homebrew/opt/llvm/bin/llvm-objcopy'
    nm = shutil.which('llvm-nm') or '/opt/homebrew/opt/llvm/bin/llvm-nm'
    subprocess.run([clang, '--target=aarch64-none-elf', '-c', asm, '-o', obj], check=True)
    subprocess.run([lld, f'-Ttext={va:#x}', *[f'--defsym={name}={value:#x}' for name, value in symbols.items()], '-e', '_start', obj, '-o', elf], check=True)
    subprocess.run([objcopy, '-O', 'binary', elf, binary], check=True)
    starts = []
    for line in subprocess.run([nm, '-n', str(elf)], capture_output=True, text=True, check=True).stdout.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == '_start':
            starts.append(int(parts[0], 16))
    if starts != [va]:
        raise SystemExit(f'Assembled _start {starts} does not match placement {va:#x}')
    return binary.read_bytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('kernel', type=Path, help='the COPY of the kernel to patch in place')
    parser.add_argument('--reset-delay', type=int, default=6, help='seconds before the reset')
    parser.add_argument('--reset-after', metavar='SYMBOL', help='place the reset after this call in arm_init instead of stage 3')
    parser.add_argument('--reset-before', action='store_true', help='reset at the call site before invoking SYMBOL (requires --reset-after)')
    parser.add_argument('--panic-screen', action='store_true', help='draw panic() messages on the screen')
    parser.add_argument('--no-reset', action='store_true', help='no reset probe at all')
    parser.add_argument('--occurrence', type=int, default=1, help='which call to SYMBOL (1 = first)')
    parser.add_argument('--in', dest='function', default='_arm_init', help='function that makes the call (default _arm_init)')
    parser.add_argument('--caller-data', nargs=3, type=lambda x: int(x, 0))
    parser.add_argument('--caller-shift', type=int, choices=range(2, 25))
    parser.add_argument('--probe-symbols', type=Path)
    parser.add_argument('--peridot-timer', action='store_true')
    parser.add_argument('--watchdog-idle', type=int)
    parser.add_argument('--watchdog-absolute', type=int)
    parser.add_argument('--watchdog-reset-grace', type=int)
    early_reset = parser.add_mutually_exclusive_group()
    early_reset.add_argument('--reset-at-mmu-enable', action='store_true',
                             help='request PSCI reset immediately after SCTLR_EL1 and ISB')
    early_reset.add_argument('--reset-at-arm-init', action='store_true',
                             help='request PSCI reset at the native arm_init entry')
    early_reset.add_argument('--reset-before-platform-init', action='store_true',
                             help='request PSCI reset before arm_init calls PE_init_platform')
    parser.add_argument('--progress-grid', action='store_true')
    parser.add_argument('--no-display-grid', action='store_true',
                        help='keep progress/watchdog scratch heartbeat without drawing green debug grid on framebuffer')
    parser.add_argument('--critical-exit-log', action='store_true',
                        help='flush the critical process exit message to BootLog before drawing')
    parser.add_argument('--mac-notify-grid', action='store_true',
                        help='capture MAC vnode notify callback targets before calling them')
    parser.add_argument('--mac-notify-grid-hold', action='store_true',
                        help='hold after drawing the first MAC vnode notify callback')
    parser.add_argument('--amfi-vtable-grid-hold', action='store_true',
                        help='display the AMFI authenticated vtable target and hold')
    parser.add_argument('--amfi-getter-grid-hold', action='store_true',
                        help='display the AMFI cs-object getter field and hold')
    parser.add_argument('--lock-grid', action='store_true',
                        help='capture the original LR entering lck_mtx assertion helpers')
    storage = parser.add_mutually_exclusive_group()
    storage.add_argument('--ufs-grid', action='store_true')
    storage.add_argument('--layout-grid', action='store_true')
    # Parse the optional storage display only for a timed progress probe.
    args = parser.parse_args()
    if (args.ufs_grid or args.layout_grid) and not args.progress_grid:
        parser.error('UFS grid requires progress grid')
    if args.progress_grid and not args.caller_data:
        parser.error('progress grid requires fatal caller diagnostics')
    if args.no_display_grid and not args.progress_grid:
        parser.error('--no-display-grid requires --progress-grid')
    if args.critical_exit_log and not args.progress_grid:
        parser.error('critical exit log requires the timed progress grid')
    if args.lock_grid and not args.caller_data:
        parser.error('lock grid requires fatal caller diagnostics')
    if args.peridot_timer and (args.panic_screen or args.no_reset):
        parser.error('peridot timer requires a timed reset and exclusive padding')
    if (args.reset_at_mmu_enable or args.reset_at_arm_init or args.reset_before_platform_init) and not args.peridot_timer:
        parser.error('the early reset probe requires the fallback timer')
    arm_init_reset = args.reset_at_arm_init or args.reset_before_platform_init
    if arm_init_reset and not args.caller_data:
        parser.error('the arm_init reset probes require the fileset diagnostics layout')
    fatal_caller = (args.reset_before and args.peridot_timer and
                    args.function == '_unixnu_fileset_unmapped' and args.reset_after == '_panic')
    # An earlier stage 4 site only needs the reserved caller scratch to keep the
    # diagnostics layout identical; the fatal caller grid itself never runs.
    early_stage4 = (args.peridot_timer and args.progress_grid and args.reset_after is not None
                    and args.reset_after != '_panic')
    if args.caller_shift is not None and not fatal_caller:
        parser.error('caller timing is only available at the fatal unmapped call')
    if args.caller_data and not (fatal_caller or early_stage4):
        parser.error('caller timing is only available at the fatal unmapped call')
    if args.reset_before and not args.reset_after:
        raise SystemExit('--reset-before requires --reset-after')
    data = bytearray(args.kernel.read_bytes())
    load_segments(data)
    symbol_file = args.probe_symbols or args.kernel
    symbols = kernel_symbols(symbol_file)
    symbol_names = {name: va for va, name in symbols.items()}
    # Keep the candidate kernel's own data symbols available for diagnostics.
    # With --probe-symbols, the external native symbol file is intentionally
    # filtered to its executable segment below.  That is correct for locating
    # calls in the fileset, but it used to discard data-only symbols such as
    # _max_mem and _vm_page_pages, making the panic renderer fail before the
    # payload was built.  The candidate layout is the authoritative address
    # space for the patched image, so merge its data symbols after rebasing.
    candidate_symbols = kernel_symbols(args.kernel) if args.probe_symbols else symbols
    names = {name: va for va, name in symbols.items()}
    candidate_names = {name: va for va, name in candidate_symbols.items()}
    if args.caller_data:
        old, new, size = args.caller_data
        # The native symbol image and fileset use different DATA addresses.
        # An address from the native image can still land in an unrelated
        # file-backed fileset segment, so resolve console data in the fileset.
        console = candidate_names.get('_vinfo', candidate_names.get('_boot_progress_panic_vinfo'))
        if console is None:
            raise SystemExit('No console vinfo symbol retained in the candidate kernel')
        # The fileset linker may place the live console outside the old DATA
        # window assumed by the probe caller.  Validate against the patched
        # kernel's own segments, which are the authoritative file layout.
        if not any(vmaddr <= console < vmaddr + min(vmsize, filesize)
                   for vmaddr, vmsize, _, filesize in SEGMENTS):
            raise SystemExit(f'No file-backed console vinfo at {console:#x}')
        file_offset(console + 23)
        print(f'peridot framebuffer console address {console:#x}')
    if args.probe_symbols:
        if struct.unpack_from('<I', data, 12)[0] != 12:
            parser.error('external symbols require a fileset kernel')
        # Only the executable segment moves by the entry delta. Data segments
        # are laid out separately and must never be used for panic rendering.
        source = symbol_file.read_bytes()
        entry = unixthread_pc(source)
        delta = unixthread_pc(data) - entry
        load_segments(source)
        base, _, _, size = next(s for s in SEGMENTS if s[0] <= entry < s[0] + s[3])
        symbols = {va + delta: name for va, name in symbols.items() if base <= va < base + size}
        load_segments(data)
    kernel_names = rebase(symbol_file, data, symbols)
    if args.probe_symbols:
        candidate_names = {name: va for va, name in candidate_symbols.items()}
        # A DEVELOPMENT kernel and a RELEASE fileset can contain the same
        # functions at different addresses because their prelinked contents
        # are laid out differently.  Prefer every symbol that the candidate
        # itself retains, rather than using an entry-point delta for it.
        for name, address in candidate_names.items():
            for old in [va for va, symbol in symbols.items() if symbol == name]:
                del symbols[old]
            symbols[address] = name
            kernel_names[name] = address
        for name in ('_max_mem', '_vm_page_pages', '_vm_page_free_count', '_initproc',
                     '_boot_progress_panic_text', '_boot_progress_panic_vinfo',
                     '_boot_progress_ext', '_vinfo'):
            if name in candidate_names:
                kernel_names[name] = candidate_names[name]
                symbols[candidate_names[name]] = name
    # RELEASE fileset kernels may omit the DEVELOPMENT-only
    # _boot_progress_ext symbol.  Use a candidate-owned symbol when it is
    # present, otherwise reserve a zero-filled page in the candidate's
    # writable __DATA segment.  Never rebase the DEVELOPMENT address into an
    # unrelated fileset segment.
    diag = candidate_names.get('_boot_progress_ext')
    if diag is not None and not data_backed(diag, 0x300):
        diag = None
    if args.caller_data and diag is None:
        diag = data_scratch(data, 0x300, 0x100)
        kernel_names[diag] = '_boot_progress_ext'
        symbols[diag] = '_boot_progress_ext'
        print(f'allocated candidate __DATA diagnostic scratch at {diag:#x}')
    if args.caller_data and not diag:
        raise SystemExit('Saved-state diagnostics require candidate __DATA scratch')
    if args.caller_data:
        # SM8635 has no Apple RTC provider. Keep resource discovery and calendar
        # initialization when the fileset retains this exact call sequence.
        # A relinked fileset may inline or omit the probe wrapper; the saved
        # state diagnostics do not depend on it, so skip this optional timing
        # cap instead of failing the packaging step.
        wait_calls = 0
        if '_IOKitInitializeTime' in kernel_names:
            try:
                wait, _ = find_call(data, symbols, '_IOKitInitializeTime',
                                    '__ZN9IOService14waitForServiceEP12OSDictionaryP13mach_timespec', 1)
                wait_calls = 1
            except (KeyError, ValueError, SystemExit):
                wait = 0
        if wait_calls == 1:
            rtc = kernel_names['_IOKitInitializeTime'] + 16
            if struct.unpack_from('<II', data, file_offset(rtc)) != (0x528003c8, 0xf90007e8):
                raise SystemExit('Unexpected IORTC timeout initialization')
            calendar, _ = find_call(data, symbols, '_IOKitInitializeTime', '_clock_initialize_calendar', 1)
            if wait != rtc + 28 or calendar != wait + 4:
                raise SystemExit('Unexpected IORTC control flow')
            struct.pack_into('<I', data, file_offset(rtc), 0x52800028)  # mov w8, #1
            print('peridot timed fileset: IORTC wait capped at 1 second')
    def word(va):
        return struct.unpack_from('<I', data, file_offset(va))[0]

    expected = {ENTRY_VA: branch(ENTRY_VA, START_FIRST_CPU), MMU_ENABLE_VA: 0xD5181000, AFTER_MMU_VA: 0xD2A00600}
    for va, value in expected.items():
        if word(va) != value:
            raise SystemExit(f'{va:#x} holds {word(va):#010x}, expected {value:#010x}: not the kernel these probes are for')
    if args.panic_screen and args.reset_after:
        # Stage 4 replaces stage 3. Pack only the active slots after the
        # entry branch, keeping the checked end before the vector page.
        first = (ENTRY_VA + 4 + 15) & ~15
        CAVES.update({stage: first + index * CAVE_SIZE for index, stage in enumerate((1, 2, 4))})
    for va in CAVES.values():
        if any(data[file_offset(va):file_offset(va) + CAVE_SIZE]):
            raise SystemExit(f'Padding at {va:#x} is not empty')

    # (site, cave stage, symbols the cave is linked with)
    sites = [(ENTRY_VA, 1, {'target': START_FIRST_CPU}),
             (MMU_ENABLE_VA, 2, {'target': MMU_ENABLE_VA + 4})]
    if args.no_reset:
        description = 'no reset probe'
    elif args.reset_after:
        call_va, callee = find_call(data, symbols, args.function, args.reset_after, args.occurrence)
        sites.append((call_va, 4, {'callee': callee, 'target': call_va + 4}))
        description = f'stage 4 reset {"before" if args.reset_before else "after"} call #{args.occurrence} to {args.reset_after} in {args.function} (at {call_va:#x})'
    else:
        sites.append((AFTER_MMU_VA, 3, {'target': AFTER_MMU_VA + 4}))
        description = f'stage 3 reset {args.reset_delay} s after the MMU is on'

    with tempfile.TemporaryDirectory() as tmp:
        if args.peridot_timer:
            timer = (max(CAVES.values()) + CAVE_SIZE + 15) & ~15
            timer_source = (ROOT / 'scripts/peridot-timer.S').read_text()
            timer_limits = watchdog_constants(timer_source)
            requested_limits = {
                'IDLE': args.watchdog_idle,
                'ABSOLUTE': args.watchdog_absolute,
                'RESET_GRACE': args.watchdog_reset_grace,
            }
            for name, value in requested_limits.items():
                if value is None:
                    continue
                timer_source = re.sub(
                    rf'^(\s*\.equ\s+WATCHDOG_{name}_SECONDS,\s*)\d+(\s*)$',
                    rf'\g<1>{value}\g<2>',
                    timer_source,
                    flags=re.M,
                )
            timer_limits = watchdog_constants(timer_source)
            if not 0 <= timer_limits['RESET_GRACE'] <= 30:
                raise SystemExit('Invalid watchdog reset grace')
            progress_timer = args.progress_grid and not (args.ufs_grid or args.layout_grid)
            if progress_timer:
                timer_source = '#define TRACK_PROGRESS 1\n' + timer_source
                print(
                    'progress watchdog '
                    f"{timer_limits['IDLE']}s idle "
                    f"{timer_limits['ABSOLUTE']}s absolute "
                    f"{timer_limits['RESET_GRACE']}s reset grace"
                )
            code = assemble(timer_source, timer,
                            {'target': START_FIRST_CPU}, Path(tmp))
            start = file_offset(timer)
            if (not code or timer + len(code) > PANIC_CAVE_END or
                    file_offset(timer + len(code) - 1) != start + len(code) - 1 or
                    any(data[start:start + len(code)])):
                raise SystemExit('No space for peridot reset timer')
            data[start:start + len(code)] = code
            sites[0][2]['target'] = timer
            if progress_timer:
                description += (
                    f", peridot CPU1 reset timer at {timer:#x} "
                    f"({timer_limits['IDLE']}s idle, {timer_limits['ABSOLUTE']}s absolute, "
                    f"{timer_limits['RESET_GRACE']}s reset grace)"
                )
            else:
                description += (
                    f", peridot CPU1 reset timer at {timer:#x} "
                    f"({timer_limits['IDLE']}s fixed)"
                )
        if args.caller_data:
            grid = (timer + len(code) + 15) & ~15
            caller = (ROOT / 'scripts/peridot-caller.S').read_text()
            if args.no_display_grid:
                caller = '#define NO_DISPLAY_GRID 1\n' + caller
            draw = assemble(caller, grid, {'vinfo': console, 'record_data': diag + 0x100}, Path(tmp))
            start = file_offset(grid)
            if (not draw or grid + len(draw) > PANIC_CAVE_END or
                    file_offset(grid + len(draw) - 1) != start + len(draw) - 1 or any(data[start:start+len(draw)])):
                raise SystemExit('No space for caller grid')
            data[start:start+len(draw)] = draw
            extra = (grid + len(draw) + 15) & ~15
            if args.ufs_grid:
                add_ufs_grid(data, symbols, grid, extra, Path(tmp))
                extra += 64
            if args.layout_grid:
                add_layout_grid(data, symbols, kernel_names['_panic'], grid, extra, Path(tmp))
                extra += 80
            if args.progress_grid:
                extra = add_progress_grid(data, symbols, extra, console, Path(tmp), no_display_grid=args.no_display_grid)
                slot_va, slot_bytes = loader_stub_slot(data)
                padding_start = slot_va + len(slot_bytes)
                padding_end = (padding_start + 4095) & ~4095
                extra = add_init_reason_grid(
                    data, symbols, grid, extra, Path(tmp),
                    fallback_range=(padding_start, padding_end))
                if any(stage == 3 for _, stage, _ in sites):
                    raise SystemExit('Stage 3 is reserved for user exception records')
                add_user_records(data, symbols, diag, Path(tmp))
                padding_start = add_sigabrt_records(
                    data, symbols, diag, kernel_names['_initproc'],
                    padding_start, padding_end, Path(tmp))
                log_wrapper = (add_exit_log(data, candidate_names, grid, padding_start, padding_end, Path(tmp))
                               if args.critical_exit_log else None)
                extra = add_exit_grid(data, symbols, grid, extra, Path(tmp), log_wrapper=log_wrapper)
            if args.mac_notify_grid:
                extra = add_mac_notify_grid(data, symbols, extra, console, Path(tmp),
                                            hold=args.mac_notify_grid_hold)
            if args.amfi_vtable_grid_hold:
                extra = add_amfi_vtable_grid(data, extra, console, Path(tmp), hold=True)
            if args.amfi_getter_grid_hold:
                extra = add_amfi_getter_grid(data, extra, console, Path(tmp), hold=True)
            lock_symbols = {'_lck_mtx_unlock_slow', '___lck_mtx_not_owned_panic'}
            if args.lock_grid and lock_symbols <= set(symbols.values()):
                # Lock helpers and the slow unlock path are all fatal for this
                # diagnostic. Capture their incoming LR before any nested
                # panic call can replace it.
                # The first entry instruction is a single four-byte branch and
                # the remaining bytes before stage 1 are zero padding.  Keep the
                # small lock wrapper here so growth of the later diagnostic
                # tables cannot leave it one word past PANIC_CAVE_END.
                lock_base = CAVES[1] - 0x10
                lock_body_branch = branch(lock_base + 8, grid + 20)
                lock_source = f'''\
.text
.global _start
_start:
  ldr w0, [sp, #24]
  orr w0, w0, #0x40000000
  .inst {lock_body_branch:#x}
'''
                lock_code = assemble(lock_source, lock_base, {}, Path(tmp))
                lock_start = file_offset(lock_base)
                if len(lock_code) != 12 or lock_base + len(lock_code) > PANIC_CAVE_END or any(data[lock_start:lock_start + len(lock_code)]):
                    raise SystemExit(
                        f'Lock caller grid cave is not empty or too small: '
                        f'base={lock_base:#x} extra={extra:#x} '
                        f'bytes={data[lock_start:lock_start + len(lock_code)].hex()} '
                        f'end={PANIC_CAVE_END:#x}'
                    )
                data[lock_start:lock_start + len(lock_code)] = lock_code
                site, target = find_call(data, symbols, '_lck_mtx_unlock_slow',
                                         '___lck_mtx_not_owned_panic', 1)
                struct.pack_into('<I', data, file_offset(site), branch(site, lock_base))
                print(f'lock caller grid {site:#x} _lck_mtx_unlock_slow -> {lock_base:#x}')
            elif args.lock_grid:
                print('lock caller grid skipped: required lock symbols are absent')
            owner_panic = '___lck_mtx_owned_panic'
            owner_paths = {
                '_lck_mtx_assert': (0x08, 0xa9027bfd, 0x910083fd),
                '_lck_mtx_lock_contended': (0x1c, 0xa9067bfd, 0x910183fd),
            }
            if (args.lock_grid and args.progress_grid
                    and {owner_panic, *owner_paths} <= set(symbols.values())):
                owner_sites = []
                for name, (frame_offset, save, setup) in owner_paths.items():
                    start = kernel_names[name] + frame_offset
                    calls = call_sites(data, symbols, name, owner_panic)
                    if len(calls) != 1 or (word(start), word(start + 4)) != (save, setup):
                        print(f'owned mutex caller grid skipped: unrecognized {name} frame or call')
                        break
                    owner_sites.append(calls[0][0])
                else:
                    # At these fatal call sites x29 still points to the
                    # checked frame. Use the saved caller LR, not the address
                    # of the common panic helper. Only display its low bits.
                    base = find_exec_zero_cave(data, 16, padding_start, padding_end)
                    body_branch = branch(base + 12, grid + 20)
                    owner_code = assemble(f'''\
.text
.global _start
_start:
  ldr w0, [x29, #8]
  mov w1, #5
  bfi w0, w1, #28, #4
  .inst {body_branch:#x}
''', base, {}, Path(tmp))
                    if len(owner_code) != 16:
                        raise SystemExit('Unexpected owned mutex caller grid size')
                    offset = file_offset(base)
                    data[offset:offset + len(owner_code)] = owner_code
                    for site in owner_sites:
                        struct.pack_into('<I', data, file_offset(site), branch(site, base))
                        print(f'owned mutex caller grid {site:#x} -> {base:#x}')
            # Also capture native panic callers. Keep PACIBSP at entry for BTI.
            # Both paths are fatal and park until CPU1 resets the device.
            panic = kernel_names['_panic']
            if (draw[8:12] not in (struct.pack('<I', 0xb94003e0), struct.pack('<I', 0x2a1e03e0)) or
                    word(panic) != 0xd503237f or word(panic + 4) != 0xd10083ff):
                raise SystemExit('Unexpected panic prologue or caller grid entry')
            struct.pack_into('<I', data, file_offset(panic + 4), branch(panic + 4, grid + 8))
            stack_chk = kernel_names.get('___stack_chk_fail')
            if (args.progress_grid and stack_chk is not None
                    and word(stack_chk) == 0xd503237f and word(stack_chk + 4) == 0xd10083ff):
                chk_base = find_exec_zero_cave(data, 16, padding_start, padding_end)
                chk_branch = branch(chk_base + 12, grid + 20)
                chk_code = assemble(f'''\
.text
.global _start
_start:
  mov w0, w30
  mov w1, #4
  bfi w0, w1, #28, #4
  .inst {chk_branch:#x}
''', chk_base, {}, Path(tmp))
                if len(chk_code) != 16:
                    raise SystemExit('Unexpected stack_chk_fail caller grid size')
                chk_off = file_offset(chk_base)
                data[chk_off:chk_off + len(chk_code)] = chk_code
                struct.pack_into('<I', data, file_offset(stack_chk + 4), branch(stack_chk + 4, chk_base))
                print(f'stack_chk_fail caller grid {stack_chk + 4:#x} -> {chk_base:#x}')
            fault, _ = find_call(data, symbols, '_panic_with_thread_kernel_state', '_panic', 1)
            # Verify the saved state PC load and Darwin variadic argument layout.
            if (word(fault - 0xc0) != 0xf9408688 or word(fault - 0x10) != 0xa900b3e8 or
                    word(fault - 4) != 0xf90003f3 or
                    draw[16:20] != struct.pack('<I', branch(grid + 16, grid + len(draw) - 20)) or
                    draw[-20:-12] not in (
                        struct.pack('<II', 0xb9413be0, 0x53047c00),
                        struct.pack('<II', 0xb9400be0, 0xd503201f),
                    )):
                raise SystemExit('Unexpected fault frame or PC grid entry')
            struct.pack_into('<I', data, file_offset(fault), branch(fault, grid + 16))
            description += f', fatal caller grid at {grid:#x}, panic at {panic:#x}, fault PC at {fault:#x}'
        if args.reset_at_arm_init:
            arm_init = kernel_names['_arm_init']
            if word(arm_init) != 0xd503237f or (word(arm_init + 4) & 0xffc003ff) != 0xd10003ff:
                raise SystemExit('Unexpected arm_init entry prologue')
            sites[-1] = (arm_init + 4, 4, {})
            description += f', reset at arm_init entry {arm_init:#x}'
        if args.reset_before_platform_init:
            call, _ = find_call(data, symbols, '_arm_init', '_PE_init_platform', 1)
            sites[-1] = (call, 4, {})
            description += f', reset before PE_init_platform at {call:#x}'
        for site, stage, symbols in sites:
            stage_start = file_offset(CAVES[stage])
            if any(data[stage_start:stage_start + CAVE_SIZE]):
                raise SystemExit(f'Stage {stage} padding was used by another probe')
            if arm_init_reset and stage == 4:
                source = SOURCES[3].format(ticks=TIMEBASE)
            elif (args.caller_data and stage == 4
                  and args.function == '_unixnu_fileset_unmapped'):
                if word(site - 12) != 0xf90003fe:
                    raise SystemExit('Expected saved return PC')
                struct.pack_into('<I', data, stage_start, branch(CAVES[stage], grid))
                continue
            else:
                source = RESET_BEFORE if (stage == 4 and args.reset_before) else SOURCES[stage].format(ticks=TIMEBASE * args.reset_delay)
            if stage == 2 and args.reset_at_mmu_enable:
                source = source.removesuffix("  b target\n") + """\
  mov w0, #9
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
1:
  b 1b
"""
                description += ', PSCI reset immediately after MMU enable'
            if stage == 4 and args.caller_shift is not None:
                # The noreturn diagnostic has stored the stripped return PC in
                # the first panic argument. Encode one nibble in reset time.
                if word(site - 12) != 0xf90003fe:
                    raise SystemExit('Expected str x30, [sp] before the panic')
                source = source.replace('_start:\n', f"""_start:
  ldr x6, [sp]
  ubfx x6, x6, #{args.caller_shift}, #4
  mrs x7, cntfrq_el0
  mrs x8, cntpct_el0
  madd x8, x6, x7, x8
2:
  isb
  mrs x9, cntpct_el0
  cmp x9, x8
  b.lo 2b
""")
                description += f', caller bits {args.caller_shift}..{args.caller_shift+3} seconds'
            code = assemble(source, CAVES[stage], symbols, Path(tmp))
            if len(code) > CAVE_SIZE:
                raise SystemExit(f'Stage {stage} code is too large')
            data[stage_start:stage_start + len(code)] = code
    for site, stage, _ in sites:
        struct.pack_into('<I', data, file_offset(site), branch(site, CAVES[stage]))
    if args.panic_screen:
        # Right after the last probe cave in use, so the padding is shared as tightly as possible.
        PANIC_CAVE = max(CAVES[stage] for _, stage, _ in sites) + CAVE_SIZE
        if word(PANIC_VA) in (0, 0xFFFFFFFF) or any(data[file_offset(PANIC_CAVE):file_offset(PANIC_CAVE_END)]):
            raise SystemExit('panic() or the panic screen padding is not as expected')
        with tempfile.TemporaryDirectory() as tmp:
            code, load, entry = assemble_c(ROOT / 'scripts/xnu-panic-screen.c', PANIC_CAVE, Path(tmp), kernel_names)
            common_entry = panic_common_entry(Path(tmp), code, load)
        if load + len(code) > PANIC_CAVE_END:
            raise SystemExit(f'panic screen is {len(code):#x} bytes at {load:#x}, the padding ends at {PANIC_CAVE_END:#x}')
        if any(data[file_offset(load):file_offset(load) + len(code)]):
            raise SystemExit(f'Padding at {load:#x} is not empty')
        data[file_offset(load):file_offset(load) + len(code)] = code
        struct.pack_into('<I', data, file_offset(PANIC_VA), branch(PANIC_VA, entry))
        common = kernel_names.get('_panic_trap_to_debugger')
        if common is None or word(common) in (0, 0xFFFFFFFF):
            raise SystemExit('Common panic funnel is missing; refuse a partially covered panic screen')
        struct.pack_into('<I', data, file_offset(common), branch(common, common_entry))
        description += f', panic screen ({len(code):#x} bytes at {entry:#x}; common funnel at {common:#x})'
    if args.caller_data and args.progress_grid and loader_stub_slot(data) != (slot_va, slot_bytes):
        raise SystemExit('An entry probe modified the XNULDRST handoff record')
    args.kernel.write_bytes(data)
    print(f'patched {args.kernel.name}: stage 1 blue bar, stage 2 magenta bar, {description}')

if __name__ == '__main__':
    main()
