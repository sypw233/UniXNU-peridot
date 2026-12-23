#!/usr/bin/env python3
"""Build weak defaults for optional peridot kernel providers."""
import json
from pathlib import Path
import subprocess

from kernel_target import check_object

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/peridot-kernel-stubs'
RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json'
SOURCE = ROOT / 'scripts/peridot-kernel-stubs.c'

record = json.loads(RECORD.read_text().strip().rstrip(','))
OUT.mkdir(parents=True, exist_ok=True)
destination = OUT / 'PeridotKernelStubs.o'
arguments = record['arguments']
command = []
index = 0
while index < len(arguments):
    value = arguments[index]
    if value == record['file']:
        command.append(str(SOURCE))
    elif value == '-o':
        command.extend(['-o', str(destination)])
        index += 1
    elif value.startswith('-std='):
        command.append('-std=gnu11')
    elif value in ('-fno-rtti', '-fno-exceptions', '-fno-threadsafe-statics',
                   '-fno-c++-static-destructors', '-nostdinc++'):
        pass
    else:
        command.append(value)
    index += 1
command.extend(['-Wno-everything', '-Wno-unused-command-line-argument'])
subprocess.run(command, cwd=record['directory'], check=True)
check_object(destination.read_bytes(), SOURCE.name)

archive = OUT / 'libPeridotKernelStubs.a'
archive.unlink(missing_ok=True)
subprocess.run(['xcrun', 'ar', 'rcs', archive, destination], check=True)
print(archive)
