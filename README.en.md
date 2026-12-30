# UniXNU peridot

[中文](README.md)

Independent UniXNU device repository for the Xiaomi POCO F6 / Redmi Turbo 3 (`peridot`, Qualcomm SM8635). It contains the board configuration, SM8635/Cliffs board code, device patches, modified component snapshots, diagnostic tools and porting records.

The local SoC feed in [feeds.toml](feeds.toml) reads `../UniXNU-sm8635-common`. Use the [`xnu-43bit` branch](https://github.com/sypw233/UniXNU-sm8635-common/tree/xnu-43bit) with the changes through `78852315103226a5336a27881dbcfe9a038ac07d`. This checkout supplies the SM8635 configuration, DTSI, XNU patches and `Sm8635Platform` kit. Local sources follow the checked-out revision and are omitted from `unixnu.lock`.

Target system: **iOS 27.0.1 (`24A446`)** with the V57AP (`iPhone18,3`) arm64e kernel and ADT ABI, native 16 KiB page tables and the V57AP OS profile (`ios-27.0.1-24A446-v57ap`). The hardware device tree remains peridot.

## Current status

The table summarizes milestones across device builds. The interaction results from the earlier D17AP runs and the V57AP M0 measurements below apply to their respective test images.

| Area | Status | Details |
| --- | --- | --- |
| Firmware and boot | Working (temp boot) | Temporary boot images reach the grid-free iOS 27.0.1 (`24A446`) Lock Screen and operable Home Screen (supports Setup skip; with the debug-path CPU-only icon-service cache, wallpaper, clock, Home icons and Settings open on device). |
| CPU and interrupts | Working (basic) | Both 7-core timer builds (`cpumask=0xfd`, reserving CPU1 for the watchdog) and 8-core `--panic-only` builds bring all enabled cores online on hardware (`armcpu-spi-ipi=1`, `armcpu-self-ipi=1`, `armcpu-edge=1`) with a verified 600s 8-core run; full multi-core performance and power qualification remain in progress. |
| Memory and SMMU | In development | Adreno 735 GPU/GMU SMMU and touch SPI `apps_smmu` stream `0xa3` VA64 bypass are verified on device; `owned_memory_size` is raised to 6 GiB (`0x180000000`), while RAM Data remains volatile. |
| Storage and root | In development | A read-only source root with volatile RAM Data (including Setup-skip Data seeds and 32 GiB Data layout support) reaches the live desktop. Apple root authentication, personalized Image4 validation, persistent Data and a writable root are not yet verified. |
| Display | Working (basic) | The V57AP configuration at device commit `bec5f60` requests `vsync=60`, `fb-bgra=1` and `dpu-scanout=2`. M0 recorded zero-copy DPU flips. The earlier D17AP tests also covered wallpaper composition. Sustained animation smoothness and backlight control remain open. |
| Input | Working (basic) | FocalTech FT3683G SPI (`0x5672`, GENI SE_DMA) and the in-kernel `IOHIDEventDriver` path deliver direct touch to `backboardd` (with Goodix Berlin-D fallback). Raising `kEdgeY` to 200 px verified Lock Screen swipe-up unlock and sliding on hardware (`tp:c1 -> hid:tx 1` ~`0.37 ms`); multi-touch and smooth gesture pacing remain pending. |
| GPU | Working (basic) | Adreno 735 GMU, ZAP, DCVS (13 levels `500–1114 MHz`) and NativeMetal V2 (unstripped build with constant-literal PAC fix) render on hardware. V57AP M0 used single-ring mode (`sheng-gpu-preempt=0`) to avoid the dual-ring preemption hang. No GPU hangs or page faults were recorded during that run. |
| Power | In development (diagnostic) | Includes the EPSS/PMGR registration bridge and a configurable `peridot-cpufreq` EPSS frequency switch (`board.toml` defaults to `2`, voting all enabled domains to max). Regulators, full dynamic DVFS, battery reporting and sleep/resume still need hardware validation. |
| Network and cellular | Unverified | No device record demonstrates Wi-Fi, Bluetooth or cellular data connectivity. |
| Audio | Unverified | No device record demonstrates working audio DSP, codec or end-to-end audio routing. |
| Diagnostics | Implemented | Includes a Fastboot session probe, persistent BootLog collection, camera fallback, in-place boot-args patching, PID1 `fcntl`/spawn/I/O tracing, synthetic touch stress and host tests. |

As of 2026-12-28 (baseline tag `peridot-device-baseline-20261228`, building on `ios27-bootable`), hardware runs have verified 7-core/8-core SMP bring-up and stability, Setup skip to the Lock Screen with swipe-up unlock, an operable Home Screen with icons, direct DPU scanout (`copy=0`), single-ring Adreno 735 Metal rendering (zero hangs), and opt-in EPSS frequency voting. The 2026-12-29 V57AP 16 KiB M0 baseline (capture `20261229-151304-3731f750b8`, 124 MiB payload window, 320 s autoreset) verified persistent BootLog (141 slots, 281 s, 0 errors), live `launchd`/`backboardd`/`SpringBoard`, 4,948 zero-copy DPU flips and 4,965 GPU IBs with zero GPU hangs or faults. Next steps focus on interactive smoothness and frame pacing (`launchd` `/etc/group` hot path and dual-ring preemption recovery), properly signed icon-service caches, persistent Data and remaining peripherals.

The authoritative subsystem records, evidence and limits are in [porting.toml](porting.toml).

## Documentation

| Document | Contents |
| --- | --- |
| [porting.toml](porting.toml) | Subsystem status, evidence and limits |
| [AGENTS.md](AGENTS.md) | Fastboot, evidence-selection and root-authentication rules |
| [docs/upstreaming.md](docs/upstreaming.md) | Shared-change boundaries and component origins |
| [docs/device-tests/native-metal-v2-addon.md](docs/device-tests/native-metal-v2-addon.md) | GPU, Metal, touch and device-boot progress |
| [docs/device-tests/incremental-build-boundaries.md](docs/device-tests/incremental-build-boundaries.md) | Device-test records and build boundaries |
| [docs/debugging-playbook.md](docs/debugging-playbook.md) | Device debugging, build and troubleshooting playbook |

## Repository layout

| Path | Contents |
| --- | --- |
| `board.toml`, `configs/` | Device identity, component selection and kernel options |
| `os-profiles/ios-27.0.1-24A446-v57ap/` | V57AP OS profile, kernel configuration fragment and OS patch series |
| `dts/peridot.dts` | peridot board device tree (includes `soc:dts/sm8635.dtsi`) |
| `package/` | peridot board code, linked as `kits/peridot/` in the build tree |
| `drivers/`, `kits/XnuPrelink/` | Modified device component snapshots |
| `patches/xnu/` | Device XNU patches and diagnostic patches |
| `scripts/`, `tests/peridot/` | Build, diagnostic and evidence tools, plus host tests |
| `docs/` | Upstream relationships, device tests and implementation notes |

## Build

Build this `donor/v57ap` branch alongside [sypw233/UniXNU](https://github.com/sypw233/UniXNU/tree/peridot/ios27-mainline) (`peridot/ios27-mainline`) and the SoC repository above. [porting.toml](porting.toml) records the core baseline `aa08dbe50cfdbfb965059b2c9fcb5d433d05a778`. The `[package] unixnu` path selects the checkout, so verify its revision separately.

[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) is the read-only upstream. Unmodified official `main` cannot build the complete image on its own. Build entry points, shared-change boundaries and component origins are documented in [docs/upstreaming.md](docs/upstreaming.md).

## Upstream relationship

| Repository | Relationship and responsibility |
| --- | --- |
| [hoshikv/UniXNU-peridot](https://github.com/hoshikv/UniXNU-peridot) | Base repository for the initial version, starting at `110dfa9a209af3580063e200b94cbe6a485bf5b4`. |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | Official core upstream for build tools, the component catalog, OS profiles and porting conventions. |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `main` | Upstream-sync branch of the personal core fork. It carries no peridot device customization. |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU/tree/peridot/ios27-mainline) `peridot/ios27-mainline` | Core D17AP profile, device profile resolution, V57AP policy and regression inputs, shared patches, toolchain adjustments and build hooks. |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `peridot/ios27` | Earlier D17AP-era peridot branch kept for reference. |
| [sypw233/UniXNU-sm8635-common](https://github.com/sypw233/UniXNU-sm8635-common/tree/xnu-43bit) | SM8635 chip support: `configs/sm8635.config`, `dts/sm8635.dtsi`, SoC XNU patches and `kits/Sm8635Platform/` (`xnu-43bit`, source baseline `7885231`). |
| [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) | UEFI firmware upstream providing the peridotPkg and DarwinBoot environment. |

## Acknowledgements

Thanks to the following projects and contributors for build components, hardware information, boot-path research and graphics implementation. Exact snapshot origins and pinned commits are recorded in [docs/upstreaming.md](docs/upstreaming.md).

| Category | Projects |
| --- | --- |
| UniXNU build components | [ShengUfs](https://github.com/UniXNU/ShengUfs), [ShengHidInput](https://github.com/UniXNU/ShengHidInput), [DarwinBoot](https://github.com/UniXNU/DarwinBoot), [XnuPrelink](https://github.com/UniXNU/XnuPrelink), [GopFramebuffer](https://github.com/UniXNU/GopFramebuffer), [ArmCpu](https://github.com/UniXNU/ArmCpu), [ArmDTPlatform](https://github.com/UniXNU/ArmDTPlatform), [SoftwareAES](https://github.com/UniXNU/SoftwareAES), [QcomGeniSpi](https://github.com/UniXNU/QcomGeniSpi), [AppleKeyStoreState](https://github.com/UniXNU/AppleKeyStoreState), [VerifiedRoot](https://github.com/UniXNU/VerifiedRoot), [RamBlock](https://github.com/UniXNU/RamBlock) |
| GPU and graphics stack | [Adreno740](https://github.com/UniXNU/Adreno740), [NativeMetal](https://github.com/UniXNU/NativeMetal), [Allenwdk/NativeMetal](https://github.com/Allenwdk/NativeMetal) (`feat/a735-bringup`), [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (pinned by the NativeMetal build), [Allenwdk/Adreno735](https://github.com/Allenwdk/Adreno735), [AdrenoMetal](https://github.com/UniXNU/AdrenoMetal), [AdrenoFirmware](https://github.com/UniXNU/AdrenoFirmware), [AdrenoPM4](https://github.com/UniXNU/AdrenoPM4), [AirNir](https://github.com/UniXNU/AirNir), [ArmSmmu4K](https://github.com/UniXNU/ArmSmmu4K) |
| Origins of modified snapshots | [Allenwdk/NativeAdreno](https://github.com/Allenwdk/NativeAdreno), [Allenwdk/GopFramebuffer](https://github.com/Allenwdk/GopFramebuffer), [UniXNU/ShengHidInput](https://github.com/UniXNU/ShengHidInput), [UniXNU/AdrenoMetal](https://github.com/UniXNU/AdrenoMetal), [UniXNU/XnuPrelink](https://github.com/UniXNU/XnuPrelink), [UniXNU/DarwinBoot](https://github.com/UniXNU/DarwinBoot) |
| Firmware and analysis tools | [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium), [blacktop/ipsw](https://github.com/blacktop/ipsw), [Droid-VM/macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) |
| Official reference board and docs | [UniXNU/UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng), [UniXNU/LLM-Docs](https://github.com/UniXNU/LLM-Docs) |
| peridot and SM8635 references | [WaLymT/UniXNU-sm8635-common](https://github.com/WaLymT/UniXNU-sm8635-common), [WaLymT/UniXNU-peridot](https://github.com/WaLymT/UniXNU-peridot), [hoshikv/xnu-kernel-peridot](https://github.com/hoshikv/xnu-kernel-peridot), [slayedkaito/xnu-kernel-peridot-amiaxf](https://github.com/slayedkaito/xnu-kernel-peridot-amiaxf), [Olegu621/xlamiOS-xnu-kernel](https://github.com/Olegu621/xlamiOS-xnu-kernel) |
| Shared SoC and Cliffs references | [Echo76945/unixnu-for-muyu](https://github.com/Echo76945/unixnu-for-muyu), [yehua123-oos/UniXNU-muyu-format2](https://github.com/yehua123-oos/UniXNU-muyu-format2), [Allenwdk/UniXNU-uke](https://github.com/Allenwdk/UniXNU-uke), [Allenwdk/UniXNU-sm7675-common](https://github.com/Allenwdk/UniXNU-sm7675-common), [tattwamashi/UniXNU-braveark](https://github.com/tattwamashi/UniXNU-braveark), [AodingGHS/UniXNU-chenfeng27](https://github.com/AodingGHS/UniXNU-chenfeng27) |
| Android and Linux hardware references | [zeroHYH/muyu-mainline](https://github.com/zeroHYH/muyu-mainline), [yym108/xiaomi-pad-7-pro-mainline-linux](https://github.com/yym108/xiaomi-pad-7-pro-mainline-linux), [Sunshow/xiaomi-pad-7-pro-omarchy](https://github.com/Sunshow/xiaomi-pad-7-pro-omarchy), [LineageOS/android_kernel_xiaomi_sm8635](https://github.com/LineageOS/android_kernel_xiaomi_sm8635), [OnePlusOSS/android_kernel_oneplus_sm8635](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8635), [Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common](https://github.com/Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common) |
| GPU performance and diagnostic references | [iola1999/hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale), [iola1999/hackios-xnu-kernel](https://github.com/iola1999/hackios-xnu-kernel), [iola1999/hackios-xnu-userland](https://github.com/iola1999/hackios-xnu-userland), [none24smu/UniXNU-zeta](https://github.com/none24smu/UniXNU-zeta), [tycykp/UniXNU-OnePlus-Ace5](https://github.com/tycykp/UniXNU-OnePlus-Ace5), [Lux12138/unixnu-nabu](https://github.com/Lux12138/unixnu-nabu), [zzweiqing/UniXNU-nabu](https://github.com/zzweiqing/UniXNU-nabu), [Trijal08/UniXNU-komodo](https://github.com/Trijal08/UniXNU-komodo), [mansar1337/UniXNU-vermeer](https://github.com/mansar1337/UniXNU-vermeer), [yyx2025/UniXNU-vermeer](https://github.com/yyx2025/UniXNU-vermeer) |

These projects retain the licenses and copyright notices in their respective directories. This repository is licensed under [BSD-2-Clause-Patent](LICENSE).
