#!/usr/bin/env bash
# Rebuild only host artifacts. No device access.
set -euo pipefail
cd "$(dirname "$0")/.."
cache=${UNIXNU_PERIDOT_CACHE:-$HOME/.cache/peridot27}
mkdir -p out/logs
PERIDOT_DRIVER_FILESET=1 bash scripts/build-peridot-wsl.sh
cp "$cache/port/out/peridot/ios-27.0.1-24A446/peridot/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf" out/current-native.macho
python3 tests/peridot/check_virtual_methods.py out/ipsw/24A446/kernelcache.decompressed \
    out/current-native.macho out/artifacts/driver-fileset/kernel/peridot-ios27-kernel.map.json
python3 tests/peridot/check_pmgr_abi.py
mode=--ufs-media
if [[ ${1:-} == --ufs-root ]]; then mode=--ufs-root; shift; fi
diagnostics=()
if [[ $mode == --ufs-root ]]; then
    diagnostics=(--sheng-log --sheng-log-sync --sheng-diag --sheng-autoreset 360)
fi
unshare -Ur -m "$cache/ns" python3 scripts/build-peridot-entry.py --fileset \
    --allow-unqualified-fileset --timer \
    --ipsw-trust --cpu-init 3 --checkpoint unmappedPanic --progress-grid --lock-grid "$mode" \
    "${diagnostics[@]}" "$@"
