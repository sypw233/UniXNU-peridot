# UniXNU peridot

[中文](README.zh-CN.md)

Independent UniXNU device repository for Xiaomi Poco F6 / Redmi Turbo 3 (`peridot`, Qualcomm SM8635). It provides board configuration, SM8635/Cliffs board kit sources, device patches, firmware integration, diagnostics and porting records.

The current configuration uses shared `sm8550` support from [UniXNU-sm8550-common](https://github.com/UniXNU/UniXNU-sm8550-common), pinned in [feeds.toml](feeds.toml), while the board device tree and kit code describe SM8635.

Target: **iOS 27.0.1 (`24A446`)** with the D17AP arm64e kernel and ADT ABI. The hardware device tree remains peridot. Current work is limited to temporary `fastboot boot` bring-up and evidence collection. A bootable iOS desktop has not been verified.

## Status

| Area | Status | Details |
| --- | --- | --- |
| Firmware and boot | In development | Mu-Silicium peridotPkg integration, SEC handoff patch and DarwinBoot payload path. The vendor DXE archive is a local proprietary input. |
| CPU and interrupts | In development | `ArmDTPlatform` and `ArmCpu` selected with `native_cpu_owner`. Full SMP qualification is not complete. |
| Memory and SMMU | In development | Board SMMU, LLCC and GPU memory-pool helpers. Ownership and DMA behavior are not yet qualified. |
| Storage and root | Diagnostic only | Source UFS runtime, signed policy headers and volatile RAM Data diagnostics. OS and SystemOS root mount, root authentication and persistent Data are not verified. |
| Display | Diagnostic only | D17AP 24A446 legacy display path and frame probes. No verified desktop presentation. |
| Input | In development | Goodix Berlin SPI touch sources and device probe patch. No verified desktop interaction. |
| GPU | In development | Adreno 735 GMU, SMMU, power and memory-pool kit sources. No verified GPU render or Metal desktop. |
| Power | Diagnostic only | Read-only EPSS and PMGR registration probes. No regulator, DVFS or sleep implementation. |
| Network and cellular | Planned | No Wi-Fi, Bluetooth or modem support is selected. |
| Audio | Planned | No audio DSP, codec or routing support is selected. |
| Diagnostics | Implemented | Strict live Fastboot session probe, persistent BootLog collection, camera fallback and host tests. |

The authoritative per-subsystem record, evidence and limits are in [porting.toml](porting.toml).

## Repository layout

| Path | Contents |
| --- | --- |
| `board.toml`, `configs/`, `dts/` | Board identity, component selection, kernel options, SM8635 DTSI and peridot device tree |
| `package/` | SM8635 board kit, display, touch, GPU, storage, power and diagnostic sources. In the assembled tree the device package is linked as `kits/peridot/`. |
| `drivers/` | Peridot source snapshots for Adreno740, AdrenoMetal, GopFramebuffer and DarwinBoot; they override the base submodules of the same name |
| `kits/XnuPrelink/` | Peridot XnuPrelink source snapshot with the D17AP 24A446 fixtures |
| `patches/xnu/` | Device XNU patch series and diagnostic patches |
| `scripts/` | Firmware integration, image assembly, diagnostics, evidence selection and recovery tools |
| `scripts/policies/ios-27.0.1-24A446/` | Signed policy headers and host verification metadata |
| `tests/peridot/` | Host unit tests and source checks |
| `docs/upstreaming.md` | Ownership of shared changes that are not part of this device repository |

## Build and validation

This repository follows the format 2 device model. Commands run from a UniXNU checkout placed beside the device repository. The paired core checkout is the personal fork [sypw233/UniXNU](https://github.com/sypw233/UniXNU), branch `peridot/ios27` at commit `b9ce261e28fb696816e49a01a4e57ab3ee2cc415`; [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) remains the read-only upstream. The branch carries the iOS 27.0.1 `24A446` arm64e OS profile, the shared `patches/xnu-12377/` updates, the peridot `unixnu` hooks, the Linux/WSL toolchain reuse fixes and the Mu-Silicium BootShim packaging compatibility fix, while this repository carries the board layer and the modified component snapshots.

```sh
./unixnu defconfig peridot_defconfig -D ../UniXNU-peridot
./unixnu fetch -D ../UniXNU-peridot
./unixnu status --json -D ../UniXNU-peridot
./unixnu tree -D ../UniXNU-peridot
python3 scripts/porting-record.py check --device ../UniXNU-peridot
```

The fixed device packaging entry is:

```sh
scripts/package.sh --dry-run --os ios-27.0.1-24A446 --page-size 4k --gpu-backend m2v
scripts/package.sh --check --os ios-27.0.1-24A446
UNIXNU_UNIQUE_CHIP_ID=00000001 \
scripts/package.sh --os ios-27.0.1-24A446 --page-size 4k --gpu-backend m2v \
  --uefi ../Mu-Silicium --data-ramdisk /path/to/peridot-24A446.dbr --target RELEASE
```

The complete command writes `boot/boot.img`, `payload/payload.img`,
`kernel/kernel.macho` and `package.manifest.json` under
`../UniXNU/out/peridot/ios-27.0.1-24A446/peridot/` in the final sibling layout.
`00000001` is the reproducible host packaging seed. Replace it with the target
device's real 8-hex-digit unique chip ID when building a device-bound image.
The package workflow runs the same script and uploads those files as a one-day
Actions artifact. It has read-only repository permission and creates no GitHub
Release.

The shared boundary, the paired core commit and the component snapshot origins are listed in [docs/upstreaming.md](docs/upstreaming.md). An unmodified official `UniXNU/UniXNU` `main` does not contain the peridot branch changes and cannot reproduce the full image on its own.

Required local inputs:

- Official iOS 27.0.1 `24A446` IPSW inputs. `/chosen/system-volume-auth-blob` uses the 208-byte payload of the official `SystemVolume` root-hash input with SHA-256 `aee231007968443effb4018000499430ecb1bba9a3f88cf7de6848ccbca5b148`.
- A licensed vendor DXE archive at `scripts/firmware/Binaries/peridot.tar.gz` for a complete Mu-Silicium firmware volume. The file is ignored by Git and listed in [proprietary-files.txt](proprietary-files.txt).
- A prepared Mu-Silicium checkout. Run `scripts/apply-peridot-firmware.py --uefi ../Mu-Silicium` to stage the peridot platform description and SEC patch.
- The peridot Data seed passed with `--data-ramdisk`. Its pinned SHA-256 is `20539044d8b972f8a1afd83a3a885d01a434a9860218cfb483e561d73660666a`. The seed is ignored by Git and supplied from a short-lived CI secret.

Host checks:

```sh
python -m unittest discover -s tests/peridot -p 'test_*.py'
```

Tests that need a shared UniXNU package or profile source report as skipped when that source is unavailable.

## Safety and evidence

- This project is in temporary `fastboot boot` validation. Do not run `fastboot flash`, modify `super`, `userdata` or `vbmeta`, or persist a diagnostic image.
- `fastboot devices` only proves USB enumeration. A usable session requires `scripts/peridot_fastboot.py` to claim the standard interface, send `getvar:product`, consume the response and receive the exact `OKAYperidot` result.
- Persistent `unixnu` BootLog is the primary evidence source when its baseline, boot ID, window header and parser checks pass. Camera frames are retained, and complete-frame and cropped grid reports remain independent.
- The root-hash payload is an input check. It does not prove personalized Image4 validation, root mount or desktop startup.

See [AGENTS.md](AGENTS.md) for the complete fastboot failure, evidence selection and root-authentication rules.

## Project origin and upstream relationship

| Repository | Relationship and responsibility |
| --- | --- |
| [hoshikv/UniXNU-peridot](https://github.com/hoshikv/UniXNU-peridot) | Base repository for the initial version of this project, starting from commit `110dfa9a209af3580063e200b94cbe6a485bf5b4`. The original repository contained shared profiles, CLI changes, XNU patches and peridot board files together. |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | Official core upstream for the build tools, component catalog, OS profiles and porting conventions. |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `main` | Official-sync branch of the personal core fork. It pulls and preserves upstream `UniXNU/UniXNU` updates and carries no peridot device customization. |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `peridot/ios27` | Carries the iOS 27.0.1 `24A446` OS profile, shared XNU patches, Linux/WSL toolchain adjustments and peridot build hooks. |
| [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) | Official UEFI firmware upstream for the peridotPkg and DarwinBoot firmware environment. |

During reorganization, this project followed the [official UniXNU repository contribution model](https://unixnu.com/zh/contributing/repository). Shared changes were split into the personal core fork, while board configuration, device drivers and component snapshots remain in an independent device repository. The directory structure, build entry points and repository responsibilities changed substantially, so continuing as a direct fork of the hoshikv repository no longer matches the current layout. A complete build uses both the device repository and the pinned personal core branch. Upstream synchronization and source ownership are documented in [docs/upstreaming.md](docs/upstreaming.md).

## Acknowledgements

This project uses or references several UniXNU components, SM8635 device ports and hardware-reference projects. Some participate directly in the build. Others provide register, boot-sequence, compatibility, diagnostic or failure-boundary information.

| Category | Projects |
| --- | --- |
| UniXNU build components | [UniXNU-sm8550-common](https://github.com/UniXNU/UniXNU-sm8550-common), [ShengUfs](https://github.com/UniXNU/ShengUfs), [DarwinBoot](https://github.com/UniXNU/DarwinBoot), [XnuPrelink](https://github.com/UniXNU/XnuPrelink), [GopFramebuffer](https://github.com/UniXNU/GopFramebuffer), [ArmCpu](https://github.com/UniXNU/ArmCpu), [ArmDTPlatform](https://github.com/UniXNU/ArmDTPlatform), [SoftwareAES](https://github.com/UniXNU/SoftwareAES), [QcomGeniSpi](https://github.com/UniXNU/QcomGeniSpi), [AppleKeyStoreState](https://github.com/UniXNU/AppleKeyStoreState), [VerifiedRoot](https://github.com/UniXNU/VerifiedRoot), [RamBlock](https://github.com/UniXNU/RamBlock) |
| GPU components | [Adreno740](https://github.com/UniXNU/Adreno740), [AdrenoMetal](https://github.com/UniXNU/AdrenoMetal), [AdrenoFirmware](https://github.com/UniXNU/AdrenoFirmware), [AdrenoPM4](https://github.com/UniXNU/AdrenoPM4), [AirNir](https://github.com/UniXNU/AirNir), [ArmSmmu4K](https://github.com/UniXNU/ArmSmmu4K) |
| Origins of modified component snapshots | [Allenwdk/NativeAdreno](https://github.com/Allenwdk/NativeAdreno), [Allenwdk/GopFramebuffer](https://github.com/Allenwdk/GopFramebuffer), [UniXNU/AdrenoMetal](https://github.com/UniXNU/AdrenoMetal), [UniXNU/XnuPrelink](https://github.com/UniXNU/XnuPrelink), [UniXNU/DarwinBoot](https://github.com/UniXNU/DarwinBoot) |
| peridot and SM8635 references | [WaLymT/UniXNU-sm8635-common](https://github.com/WaLymT/UniXNU-sm8635-common), [WaLymT/UniXNU-peridot](https://github.com/WaLymT/UniXNU-peridot), [hoshikv/xnu-kernel-peridot](https://github.com/hoshikv/xnu-kernel-peridot), [slayedkaito/xnu-kernel-peridot-amiaxf](https://github.com/slayedkaito/xnu-kernel-peridot-amiaxf), [Olegu621/xlamiOS-xnu-kernel](https://github.com/Olegu621/xlamiOS-xnu-kernel) |
| Shared SoC, Adreno 735 and cliffs references | [Echo76945/unixnu-for-muyu](https://github.com/Echo76945/unixnu-for-muyu), [yehua123-oos/UniXNU-muyu-format2](https://github.com/yehua123-oos/UniXNU-muyu-format2), [Allenwdk/UniXNU-uke](https://github.com/Allenwdk/UniXNU-uke), [Allenwdk/Adreno735](https://github.com/Allenwdk/Adreno735), [Allenwdk/NativeMetal](https://github.com/Allenwdk/NativeMetal), [Allenwdk/UniXNU-sm7675-common](https://github.com/Allenwdk/UniXNU-sm7675-common), [tattwamashi/UniXNU-braveark](https://github.com/tattwamashi/UniXNU-braveark), [AodingGHS/UniXNU-chenfeng27](https://github.com/AodingGHS/UniXNU-chenfeng27) |
| Android and Linux hardware references | [zeroHYH/muyu-mainline](https://github.com/zeroHYH/muyu-mainline), [yym108/xiaomi-pad-7-pro-mainline-linux](https://github.com/yym108/xiaomi-pad-7-pro-mainline-linux), [Sunshow/xiaomi-pad-7-pro-omarchy](https://github.com/Sunshow/xiaomi-pad-7-pro-omarchy), [LineageOS/android_kernel_xiaomi_sm8635](https://github.com/LineageOS/android_kernel_xiaomi_sm8635), [OnePlusOSS/android_kernel_oneplus_sm8635](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8635), [Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common](https://github.com/Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common) |
| GPU performance and diagnostic references | [iola1999/hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale), [iola1999/hackios-xnu-kernel](https://github.com/iola1999/hackios-xnu-kernel), [iola1999/hackios-xnu-userland](https://github.com/iola1999/hackios-xnu-userland), [none24smu/UniXNU-zeta](https://github.com/none24smu/UniXNU-zeta), [tycykp/UniXNU-OnePlus-Ace5](https://github.com/tycykp/UniXNU-OnePlus-Ace5), [Lux12138/unixnu-nabu](https://github.com/Lux12138/unixnu-nabu), [zzweiqing/UniXNU-nabu](https://github.com/zzweiqing/UniXNU-nabu), [Trijal08/UniXNU-komodo](https://github.com/Trijal08/UniXNU-komodo), [mansar1337/UniXNU-vermeer](https://github.com/mansar1337/UniXNU-vermeer), [yyx2025/UniXNU-vermeer](https://github.com/yyx2025/UniXNU-vermeer) |

These sources retain the licenses and copyright notices in their respective directories. This device repository is licensed under [BSD-2-Clause-Patent](LICENSE).

## Record and publication boundary

Subsystem records are maintained in [porting.toml](porting.toml). General porting conventions are documented in [UniXNU device repositories](https://unixnu.com/zh/porting/device-repository) and [porting records](https://unixnu.com/zh/porting/records).

Generated images, release directories, Apple inputs and vendor firmware are
ignored by Git. CI publishes only short-lived run artifacts. Source license
files required by the original projects remain in their source directories.

Licensed under [BSD-2-Clause-Patent](LICENSE).
