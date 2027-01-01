#!/usr/bin/env bash
# Ad-hoc sign the peridot Wi-Fi supplicant with Apple codesign on macOS.
#
# The linker-signed binary produced by build-supplicant.py is not acceptable:
# launchd and the kernel trust evaluation expect an Apple-signed ad-hoc binary
# with identifier org.unixnu.wifi.supplicant, the no-container entitlement and
# a requirements blob.  Usage:
#   scripts/sign-wifi-supplicant-macos.sh SRC DST [ENTITLEMENTS]
set -euo pipefail
if [ "$(uname -s)" != "Darwin" ]; then
    echo "sign-wifi-supplicant-macos.sh requires macOS /usr/bin/codesign" >&2
    exit 2
fi
if [ "$#" -lt 2 ]; then
    echo "usage: $0 SRC DST [ENTITLEMENTS]" >&2
    exit 2
fi
src="$1"
dst="$2"
script_dir="$(cd "$(dirname "$0")" && pwd)"
ent="${3:-$script_dir/wifi-supplicant-entitlements.plist}"
if [ ! -f "$src" ]; then
    echo "missing supplicant binary: $src" >&2
    exit 1
fi
if [ ! -f "$ent" ]; then
    echo "missing entitlements plist: $ent" >&2
    exit 1
fi
mkdir -p "$(dirname "$dst")"
cp "$src" "$dst"
/usr/bin/codesign --force --sign - --pagesize 4096 --digest-algorithm sha256 \
    --identifier org.unixnu.wifi.supplicant --entitlements "$ent" "$dst"
/usr/bin/codesign --verify --strict --verbose=4 "$dst"
/usr/bin/codesign --display --verbose=4 --entitlements :- "$dst"
