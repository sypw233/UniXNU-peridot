#!/usr/bin/env bash
# Legacy workflow for the original full peridot development checkout. The
# format 2 device repository uses the unixnu commands documented in README.md.
set -euo pipefail

repo_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cache_dir=${UNIXNU_PERIDOT_CACHE:-$HOME/.cache/peridot27}
build_dir=$cache_dir/port
toolchain_dir=$cache_dir/unixnu-linux
firmware_dir=$cache_dir/fw/Mu-Silicium
ipsw_dir=$repo_dir/out/ipsw/24A446
artifact_dir=$repo_dir/out/artifacts
job_count=${JOBS:-8}
test_seed=${UNIXNU_UNIQUE_CHIP_ID:-50455249444f5427}

for required in "$cache_dir/ns" "$build_dir/unixnu" \
    "$toolchain_dir/llvm/bin/clang" "$firmware_dir/Resources/DTBs/peridot.dtb" \
    "$ipsw_dir/kernelcache.decompressed"; do
    if [[ ! -e $required ]]; then
        printf 'Missing prepared WSL input: %s\n' "$required" >&2
        exit 1
    fi
done

# The build snapshot uses the Linux-native filesystem and its fetched feeds.
cp -a "$repo_dir/board.toml" "$repo_dir/components.toml" "$repo_dir/devices.toml" \
    "$repo_dir/feeds.toml" "$repo_dir/unixnu" "$build_dir/"
for directory in configs profiles dts scripts patches tests package; do
    cp -a "$repo_dir/$directory/." "$build_dir/$directory/"
done
for driver in Adreno735 AdrenoMetal GopFramebuffer; do
    cp -a "$repo_dir/drivers/$driver/." "$build_dir/drivers/$driver/"
done
for kit in peridot AdrenoFirmware AdrenoPM4 ArmSmmu4K AirNir; do
    cp -a "$repo_dir/kits/$kit/." "$build_dir/kits/$kit/"
done
mkdir -p "$build_dir/.cache/firmware/peridot-gpu"
cp -a "$repo_dir/.cache/firmware/peridot-gpu/." "$build_dir/.cache/firmware/peridot-gpu/"
cp "$repo_dir/kits/XnuPrelink/fileset_shape.py" "$build_dir/kits/XnuPrelink/"
cp "$repo_dir/kits/XnuPrelink/fixtures/fileset-d17ap-24A446-symbols.json" "$build_dir/kits/XnuPrelink/fixtures/"
cp "$repo_dir/kits/XnuPrelink/fixtures/fileset-24A446-v57ap-symbols.json" "$build_dir/kits/XnuPrelink/fixtures/"
cp "$repo_dir/kits/XnuPrelink/fileset_match.py" "$build_dir/kits/XnuPrelink/fileset_match.py"
cp "$repo_dir/kits/XnuPrelink/fileset_layout.py" "$build_dir/kits/XnuPrelink/fileset_layout.py"
cp "$repo_dir/kits/XnuPrelink/fileset_segmented.py" "$build_dir/kits/XnuPrelink/fileset_segmented.py"
cp "$repo_dir/kits/XnuPrelink/fileset_emit.py" "$build_dir/kits/XnuPrelink/fileset_emit.py"
cp "$repo_dir/kits/peridot/LegacyDisplaySupport27.cpp" "$build_dir/kits/peridot/LegacyDisplaySupport27.cpp"
cp "$repo_dir/kits/peridot/PeridotPower.cpp" "$build_dir/kits/peridot/"
if [[ ${PERIDOT_DRIVER_FILESET:-0} == 1 ]]; then
    # Change only the build snapshot. Standalone tests require threaded starts.
    sed -i 's/^CONFIG_XNU_KERNEL_CHAINED_FIXUPS=n$/CONFIG_XNU_KERNEL_CHAINED_FIXUPS=y/' "$build_dir/configs/peridot_defconfig"
    sed -i 's/^size_mib = 80$/size_mib = 88/' "$build_dir/board.toml"
    sed -i 's@^"kernel" = "build/xnu/fileset-reference/.*@"kernel" = "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf"@' "$build_dir/profiles/os/ios-27.0.1-24A446/profile.toml"
    artifact_dir=$artifact_dir/driver-fileset
    mkdir -p "$artifact_dir/firmware-only"
    cp -a "$repo_dir/drivers/DarwinBoot/." "$build_dir/drivers/DarwinBoot/"
fi
cd "$build_dir"

export UNIXNU_UEFI=$firmware_dir
export UNIXNU_TOOLCHAIN=$toolchain_dir
export UNIXNU_KERNELCACHE=$ipsw_dir/kernelcache.decompressed
export UNIXNU_DTB=$firmware_dir/Resources/DTBs/peridot.dtb
export JOBS=$job_count
export PATH="$cache_dir/host/usr/bin:$cache_dir/host/usr/sbin:$PATH"
export LD_LIBRARY_PATH="$cache_dir/host/usr/lib/x86_64-linux-gnu:$cache_dir/host/usr/lib/llvm-18/lib:$toolchain_dir/CommandLineTools/usr/libdispatch/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

run_build() {
    unshare -Ur -m "$cache_dir/ns" "$@"
}

# EDK II writes LLVM bitcode in CLANGPDB objects.  Selecting the compiler from
# one installation and the librarian/resource compiler from another produces
# LLVM reader errors such as "Unknown attribute kind".  Keep every tool from a
# single, complete LLVM installation and validate the release before building.
firmware_toolchain_problem() {
    local directory=$1 expected='' tool resolved
    [[ -d $directory ]] || {
        printf 'directory does not exist\n' >&2
        return 1
    }
    for tool in clang lld-link llvm-ar llvm-lib llvm-rc; do
        if [[ ! -x $directory/$tool ]]; then
            printf 'missing executable: %s/%s\n' "$directory" "$tool" >&2
            return 1
        fi
        resolved=$(readlink -f "$directory/$tool") || return 1
        if [[ -z $expected ]]; then
            expected=$(dirname "$resolved")
        elif [[ $(dirname "$resolved") != "$expected" ]]; then
            printf 'tools resolve to different installations: %s -> %s, expected %s\n' \
                "$directory/$tool" "$resolved" "$expected" >&2
            return 1
        fi
    done

    local clang_version lld_version llvm_version
    clang_version=$($directory/clang --version 2>/dev/null | grep -Eo '[0-9]+\.[0-9]+\.[0-9]+' | head -n1)
    lld_version=$($directory/lld-link --version 2>/dev/null | grep -Eo '[0-9]+\.[0-9]+\.[0-9]+' | head -n1)
    llvm_version=$($directory/llvm-ar --version 2>/dev/null | grep -Eo '[0-9]+\.[0-9]+\.[0-9]+' | head -n1)
    if [[ -z $clang_version || -z $lld_version || -z $llvm_version ]]; then
        printf 'could not determine LLVM tool versions in %s\n' "$directory" >&2
        return 1
    fi
    if [[ ${clang_version%%.*} != "${lld_version%%.*}" ||
          ${clang_version%%.*} != "${llvm_version%%.*}" ]]; then
        printf 'LLVM release mismatch: clang %s, lld-link %s, llvm-ar %s\n' \
            "$clang_version" "$lld_version" "$llvm_version" >&2
        return 1
    fi
    printf '%s %s %s\n' "$clang_version" "$lld_version" "$llvm_version"
}

firmware_toolchain_fingerprint() {
    local directory=$1 tool resolved digest
    for tool in clang lld-link llvm-ar llvm-lib llvm-rc; do
        resolved=$(readlink -f "$directory/$tool") || return 1
        digest=$(sha256sum "$resolved" | awk '{print $1}')
        printf '%s %s\n' "$tool" "$digest"
    done
}

select_firmware_toolchain() {
    local requested=${PERIDOT_FIRMWARE_CLANG_BIN:-${CLANG_BIN:-}}
    local -a candidates=()
    local directory versions
    if [[ -n $requested ]]; then
        candidates+=("$requested")
    else
        # The prepared WSL prefix carries Ubuntu 24.04's complete LLVM 18
        # installation, validated below before use.  Discover other complete
        # installs as a fallback instead of mixing their binaries.
        candidates+=("$cache_dir/host/usr/lib/llvm-18/bin")
        for directory in "$cache_dir"/host/usr/lib/llvm-*/bin; do
            [[ -d $directory ]] && candidates+=("$directory")
        done
        if command -v clang >/dev/null 2>&1; then
            directory=$(readlink -f "$(command -v clang)")
            candidates+=("$(dirname "$directory")")
        fi
        candidates+=("$toolchain_dir/llvm/bin")
    fi

    for directory in "${candidates[@]}"; do
        if versions=$(firmware_toolchain_problem "$directory"); then
            printf 'Firmware CLANGPDB toolchain: %s (clang/lld/llvm-ar %s)\n' \
                "$directory" "$versions" >&2
            printf '%s\n' "$directory"
            return 0
        fi
        if [[ -n $requested && $directory == "$requested" ]]; then
            printf 'Invalid PERIDOT_FIRMWARE_CLANG_BIN/CLANG_BIN: %s\n' "$directory" >&2
            return 1
        fi
    done
    printf 'No complete, version-matched CLANGPDB toolchain found. Set PERIDOT_FIRMWARE_CLANG_BIN to a directory containing clang, lld-link, llvm-ar, llvm-lib and llvm-rc from one LLVM release.\n' >&2
    return 1
}

mkdir -p "$artifact_dir/firmware-only" "$artifact_dir/kernel" \
    "$artifact_dir/payload" "$artifact_dir/bootimg" "$artifact_dir/reference" "$repo_dir/out/logs"
firmware_fd=$artifact_dir/firmware-only/SILICIUM_UEFI.fd
if [[ -n ${PERIDOT_REUSE_FD_SHA256:-} ]]; then
    [[ $PERIDOT_REUSE_FD_SHA256 =~ ^[a-f0-9]{64}$ ]] || exit 2
    printf '%s  %s\n' "$PERIDOT_REUSE_FD_SHA256" "$firmware_fd" | sha256sum -c -
elif [[ ! -s $firmware_fd || ${PERIDOT_DRIVER_FILESET:-0} == 1 ]]; then
    firmware_clang_bin=$(select_firmware_toolchain)
    firmware_clang_bin=${firmware_clang_bin%/}/
    firmware_build_dir=$firmware_dir/Build/peridotPkg/RELEASE_CLANGPDB
    firmware_toolchain_stamp=$firmware_dir/Build/peridotPkg/.peridot-clangpdb-toolchain
    firmware_fingerprint=$(firmware_toolchain_fingerprint "$firmware_clang_bin")
    cached_fingerprint=$(cat "$firmware_toolchain_stamp" 2>/dev/null || true)
    if [[ $cached_fingerprint != "$firmware_fingerprint" ]]; then
        printf 'Firmware CLANGPDB toolchain changed or unrecorded; cleaning %s\n' "$firmware_build_dir"
        rm -rf -- "$firmware_build_dir"
        mkdir -p "$(dirname "$firmware_toolchain_stamp")"
        printf '%s\n' "$firmware_fingerprint" > "$firmware_toolchain_stamp"
    fi
    printf 'Firmware CLANG_BIN=%s\n' "$firmware_clang_bin"
    run_build env CLANG_BIN="$firmware_clang_bin" \
        python3 "$build_dir/unixnu" firmware -D "$build_dir" --target RELEASE -j "$job_count"
    cp "$firmware_dir/Build/peridotPkg/RELEASE_CLANGPDB/FV/SILICIUM_UEFI.fd" "$firmware_fd"
fi

run_build python3 unixnu defconfig peridot_defconfig -D .
# Restore pinned fileset pairings before prelink so ApplePMGR stays mapped.
if [[ ${PERIDOT_DRIVER_FILESET:-0} == 1 ]]; then
    python3 "$repo_dir/scripts/ensure-pairing-pin.py"
fi
run_build python3 unixnu kernel -D . -j "$job_count" \
    > "$repo_dir/out/logs/kernel-wsl.log" 2>&1
output_dir=$build_dir/out/peridot/ios-27.0.1-24A446/peridot
cp "$output_dir/kernel/kernel.macho" "$artifact_dir/kernel/peridot-ios27-kernel.macho"
cp "$output_dir/kernel/kernel.json" "$artifact_dir/kernel/peridot-ios27-kernel.json"
cp "$output_dir/kernel/kernel.map.json" "$artifact_dir/kernel/peridot-ios27-kernel.map.json"
if [[ ${PERIDOT_DRIVER_FILESET:-0} == 1 ]]; then
    python3 "$repo_dir/scripts/peridot_build_gate.py" \
        "$artifact_dir/kernel/peridot-ios27-kernel.macho" \
        "$artifact_dir/kernel/peridot-ios27-kernel.json" \
        --allow-unqualified \
        --output "$artifact_dir/kernel/peridot-build-gate.json"
else
    python3 "$repo_dir/scripts/peridot_build_gate.py" \
        "$artifact_dir/kernel/peridot-ios27-kernel.macho" \
        "$artifact_dir/kernel/peridot-ios27-kernel.json" \
        --output "$artifact_dir/kernel/peridot-build-gate.json"
fi
if [[ ${PERIDOT_DRIVER_FILESET:-0} == 1 ]]; then
    python3 "$repo_dir/scripts/peridot-stage-symbols.py"
    python3 "$repo_dir/tests/peridot/check_bootlog_linkage.py" "$repo_dir/out/current-native.macho"
    run_build python3 drivers/DarwinBoot/Test/test-kernel-parser.py "$artifact_dir/kernel/peridot-ios27-kernel.macho"
    python3 "$repo_dir/scripts/peridot-fileset-report.py" "$artifact_dir/kernel/peridot-ios27-kernel.json"
    python3 "$repo_dir/scripts/peridot-startup.py"
fi

run_build python3 unixnu payload -D . --target RELEASE --unique-chip-id "$test_seed" -j "$job_count" \
    > "$repo_dir/out/logs/payload-wsl.log" 2>&1
cp "$output_dir/payload/payload.img" "$artifact_dir/payload/peridot-ios27-payload.img"
cp "$output_dir/payload/payload.json" "$artifact_dir/payload/peridot-ios27-payload.json"

run_build python3 unixnu bootimg -D . --target RELEASE --unique-chip-id "$test_seed" \
    --fd "$firmware_fd" --dtb "$UNIXNU_DTB" \
    --output "$artifact_dir/bootimg/peridot-ios27-diagnostics.img" -j "$job_count" \
    > "$repo_dir/out/logs/bootimg-wsl.log" 2>&1
status_file=$repo_dir/out/logs/status.json
if [[ ${PERIDOT_DRIVER_FILESET:-0} == 1 ]]; then
    status_file=$artifact_dir/status.json
else
    cp "$output_dir/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf" \
        "$artifact_dir/kernel/peridot-standalone.macho"
fi
run_build python3 unixnu status -D . --json > "$status_file"
python3 "$repo_dir/tests/peridot/check_board.py" "$status_file" \
    --ipsw-cache "$ipsw_dir"

reference_dir=$output_dir/tree/build/xnu/fileset-reference
if [[ -s $reference_dir/mach.release.bcm2837.unstripped.noctf ]]; then
    cp "$reference_dir/mach.release.bcm2837.unstripped.noctf" "$artifact_dir/reference/release-reference.macho"
    cp "$reference_dir/snapshot-build.log" "$artifact_dir/reference/release-reference.log"
    cp "$reference_dir/source-sha256.json" "$artifact_dir/reference/release-source-sha256.json"
fi
printf 'Artifacts written under %s\n' "$artifact_dir"
printf 'The current XNU mapping report is experimental. Do not boot or flash unless it is loadable and hardware-qualified.\n'
