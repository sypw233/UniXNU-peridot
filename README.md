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

This repository follows the format 2 device model. Commands run from a UniXNU checkout placed beside the device repository. The paired core checkout is the personal fork [sypw233/UniXNU](https://github.com/sypw233/UniXNU), branch `peridot/ios27` at commit `c4fa069eb446fe6b7ae8b3d704bceed696e8dc80`; [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) remains the read-only upstream. The branch carries the iOS 27.0.1 `24A446` arm64e OS profile, the shared `patches/xnu-12377/` updates and the peridot `unixnu` hooks, while this repository carries the board layer and the modified component snapshots.

```sh
./unixnu defconfig peridot_defconfig -D ../UniXNU-peridot
./unixnu fetch -D ../UniXNU-peridot
./unixnu status --json -D ../UniXNU-peridot
./unixnu tree -D ../UniXNU-peridot
python3 scripts/porting-record.py check --device ../UniXNU-peridot
```

The shared boundary, the paired core commit and the component snapshot origins are listed in [docs/upstreaming.md](docs/upstreaming.md). An unmodified official `UniXNU/UniXNU` `main` does not contain the peridot branch changes and cannot reproduce the full image on its own.

Required local inputs:

- Official iOS 27.0.1 `24A446` IPSW inputs. `/chosen/system-volume-auth-blob` uses the 208-byte payload of the official `SystemVolume` root-hash input with SHA-256 `aee231007968443effb4018000499430ecb1bba9a3f88cf7de6848ccbca5b148`.
- A licensed vendor DXE archive at `scripts/firmware/Binaries/peridot.tar.gz` for a complete Mu-Silicium firmware volume. The file is ignored by Git and listed in [proprietary-files.txt](proprietary-files.txt).
- A prepared Mu-Silicium checkout. Run `scripts/apply-peridot-firmware.py --uefi ../Mu-Silicium` to stage the peridot platform description and SEC patch.

Host checks:

```sh
python -m pytest -q tests/peridot
```

Tests that need a shared UniXNU package or profile source report as skipped when that source is unavailable.

## Safety and evidence

- This project is in temporary `fastboot boot` validation. Do not run `fastboot flash`, modify `super`, `userdata` or `vbmeta`, or persist a diagnostic image.
- `fastboot devices` only proves USB enumeration. A usable session requires `scripts/peridot_fastboot.py` to claim the standard interface, send `getvar:product`, consume the response and receive the exact `OKAYperidot` result.
- Persistent `unixnu` BootLog is the primary evidence source when its baseline, boot ID, window header and parser checks pass. Camera frames are retained, and complete-frame and cropped grid reports remain independent.
- The root-hash payload is an input check. It does not prove personalized Image4 validation, root mount or desktop startup.

See [AGENTS.md](AGENTS.md) for the complete fastboot failure, evidence selection and root-authentication rules.

## Record and license

Subsystem records are maintained in [porting.toml](porting.toml). General porting conventions are documented in [UniXNU device repositories](https://unixnu.com/zh/porting/device-repository) and [porting records](https://unixnu.com/zh/porting/records).

Licensed under [BSD-2-Clause-Patent](LICENSE).
