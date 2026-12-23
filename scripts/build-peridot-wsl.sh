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
for driver in Adreno740 AdrenoMetal GopFramebuffer; do
    cp -a "$repo_dir/drivers/$driver/." "$build_dir/drivers/$driver/"
done
for kit in peridot AdrenoFirmware AdrenoPM4 ArmSmmu4K AirNir; do
    cp -a "$repo_dir/kits/$kit/." "$build_dir/kits/$kit/"
done
mkdir -p "$build_dir/.cache/firmware/peridot-gpu"
cp -a "$repo_dir/.cache/firmware/peridot-gpu/." "$build_dir/.cache/firmware/peridot-gpu/"
cp "$repo_dir/kits/XnuPrelink/fileset_shape.py" "$build_dir/kits/XnuPrelink/"
cp "$repo_dir/kits/XnuPrelink/fixtures/fileset-d17ap-24A446-symbols.json" "$build_dir/kits/XnuPrelink/fixtures/"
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

mkdir -p "$artifact_dir/firmware-only" "$artifact_dir/kernel" \
    "$artifact_dir/payload" "$artifact_dir/bootimg" "$artifact_dir/reference" "$repo_dir/out/logs"
firmware_fd=$artifact_dir/firmware-only/SILICIUM_UEFI.fd
if [[ -n ${PERIDOT_REUSE_FD_SHA256:-} ]]; then
    [[ $PERIDOT_REUSE_FD_SHA256 =~ ^[a-f0-9]{64}$ ]] || exit 2
    printf '%s  %s\n' "$PERIDOT_REUSE_FD_SHA256" "$firmware_fd" | sha256sum -c -
elif [[ ! -s $firmware_fd || ${PERIDOT_DRIVER_FILESET:-0} == 1 ]]; then
    # Use the librarian from the same LLVM release as the firmware compiler.
    fw_tools="$cache_dir/firmware-tools"
    mkdir -p "$fw_tools"
    ln -sfn "$(run_build which llvm-ar)" "$fw_tools/llvm-lib"
    run_build env PATH="$fw_tools:$(run_build printenv PATH)" python3 "$build_dir/unixnu" firmware -D "$build_dir" --target RELEASE -j "$job_count"
    cp "$firmware_dir/Build/peridotPkg/RELEASE_CLANGPDB/FV/SILICIUM_UEFI.fd" "$firmware_fd"
fi

run_build python3 unixnu defconfig peridot_defconfig -D .
run_build python3 unixnu kernel -D . -j "$job_count" \
    > "$repo_dir/out/logs/kernel-wsl.log" 2>&1
output_dir=$build_dir/out/peridot/ios-27.0.1-24A446/peridot
cp "$output_dir/kernel/kernel.macho" "$artifact_dir/kernel/peridot-ios27-kernel.macho"
cp "$output_dir/kernel/kernel.json" "$artifact_dir/kernel/peridot-ios27-kernel.json"
cp "$output_dir/kernel/kernel.map.json" "$artifact_dir/kernel/peridot-ios27-kernel.map.json"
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
