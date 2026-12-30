# UniXNU peridot

[English](README.en.md)

`peridot` 的独立 UniXNU 设备仓库，目标设备为小米 POCO F6 / Redmi Turbo 3（高通 SM8635，代号 `peridot`）。仓库包含板级配置、SM8635/Cliffs 板级代码、设备补丁、修改后的组件快照、诊断工具和适配记录。

[feeds.toml](feeds.toml) 从同级目录 `../UniXNU-sm8635-common` 读取 SM8635 配置、DTSI、XNU 补丁和 `Sm8635Platform`。使用 [`xnu-43bit` 分支](https://github.com/sypw233/UniXNU-sm8635-common/tree/xnu-43bit)，需包含 `78852315103226a5336a27881dbcfe9a038ac07d` 的改动。本地源以实际检出版本为准，`unixnu.lock` 不记录它。

目标系统为 **iOS 27.0.1（`24A446`）**，使用 V57AP（`iPhone18,3`）arm64e 内核与 ADT ABI、原生 16 KiB 页表和 V57AP OS profile（`ios-27.0.1-24A446-v57ap`），硬件设备树保持 peridot。

## 当前进度

下表汇总各阶段的真机结果。早期 D17AP 的交互测试和下文 V57AP M0 的运行数据分别对应各自的测试镜像。

| 部分 | 状态 | 说明 |
| --- | --- | --- |
| 固件与启动 | 已可用（临时启动） | 临时启动镜像可稳定进入无绿色调试格子的 iOS 27.0.1（`24A446`）锁屏与可操作主屏（支持跳过 Setup 向导；配合未签名调试路径的 CPU-only 图标服务缓存后，壁纸、时钟、主屏图标可见且设置应用可打开）。 |
| CPU 与中断 | 已可用（基础） | 7 核 timer 构建（`cpumask=0xfd`，CPU1 留作看门狗）与 8 核 `--panic-only` 构建均已在真机验证所启用的核心全部上线（`armcpu-spi-ipi=1`、`armcpu-self-ipi=1`、`armcpu-edge=1`）。其中 8 核构建通过 600 秒长跑，完整多核性能和功耗验证仍在进行。 |
| 内存与 SMMU | 开发中 | Adreno 735 GPU/GMU SMMU 与触摸 SPI `apps_smmu` stream `0xa3` VA64 bypass 已真机验证；板级 `owned_memory_size` 已扩至 6 GiB（`0x180000000`），RAM Data 仍为易失性。 |
| 存储与根卷 | 开发中 | 只读源根卷与易失性 RAM Data（支持跳过 Setup 种子与 32 GiB Data 布局）可进入系统桌面；Apple 根认证、个性化 Image4 验证、持久 Data 和可写根卷尚未验证。 |
| 显示 | 已可用（基础） | 设备仓库 `bec5f60` 的 V57AP 配置使用 `vsync=60`、`fb-bgra=1` 和 `dpu-scanout=2`，M0 记录到 DPU 零拷贝翻页。早期 D17AP 测试还验证了壁纸叠加。持续动画流畅度和背光控制仍待完善。 |
| 输入 | 已可用（基础） | FocalTech FT3683G SPI（`0x5672`，GENI SE_DMA）与内核 `IOHIDEventDriver` 链路已打通（保留 Goodix Berlin-D 回退），`kEdgeY=200` 已真机验证锁屏上滑解锁与滑动交互（`tp:c1 -> hid:tx 1` 约 `0.37 ms`）；多指触控与响应流畅度待进一步验证。 |
| GPU | 已可用（基础） | Adreno 735 GMU、ZAP、DCVS（13 档 `500–1114 MHz`）与 NativeMetal V2（未 strip + 无常量字面量 PAC 修复）已在真机渲染。V57AP M0 使用单环（`sheng-gpu-preempt=0`）规避双环抢占挂死，本轮未记录到 GPU 挂死或页故障。 |
| 电源 | 开发中（诊断） | 包含 EPSS/PMGR 注册桥接与可选 `peridot-cpufreq` EPSS 升频开关（`board.toml` 默认 `2`，对所有启用域投最高档）。稳压器、完整动态 DVFS、电池与休眠仍缺少真机验证。 |
| 网络与蜂窝 | 待验证 | 尚无 Wi-Fi、蓝牙或蜂窝数据连通的真机记录。 |
| 音频 | 待验证 | 尚无音频 DSP、codec 或完整音频通路的真机记录。 |
| 诊断 | 已实现 | 包含 Fastboot 活性探针、持久 BootLog 回收、摄像头回退、就地 boot-args 修改、PID1 `fcntl`/spawn/I/O 追踪、合成触控压测与主机测试。 |

截至 2026-12-28（基线标签 `peridot-device-baseline-20261228`，延续 `ios27-bootable` 里程碑），项目已在真机完成 7 核/8 核 SMP 上线与长跑、跳过 Setup 进入锁屏并上滑解锁、可操作主屏与图标渲染、DPU 直出（`copy=0`）、单环 Adreno 735 Metal 渲染（零挂死）以及 `peridot-cpufreq` EPSS 升频支持。2026-12-29 的 V57AP 16 KiB M0 基线（capture `20261229-151304-3731f750b8`，124 MiB payload，320 秒 autoreset）已验证持久 BootLog（141 槽位、281 秒、0 错误）、`launchd`/`backboardd`/`SpringBoard` 存活、4,948 次零拷贝 DPU 翻页和 4,965 个 GPU IB，GPU 零挂死、零 fault。后续重点为交互流畅度与帧率优化（`launchd` `/etc/group` 热路径与双环抢占恢复）、正式签名图标服务缓存、持久 Data 与剩余外设补齐。

各部分的权威记录、证据和限制以 [porting.toml](porting.toml) 为准。

## 文档

| 文档 | 内容 |
| --- | --- |
| [porting.toml](porting.toml) | 子系统状态、证据和限制 |
| [AGENTS.md](AGENTS.md) | Fastboot、证据选择和根认证规则 |
| [docs/upstreaming.md](docs/upstreaming.md) | 共享改动边界和组件来源 |
| [docs/device-tests/native-metal-v2-addon.md](docs/device-tests/native-metal-v2-addon.md) | GPU、Metal、触摸与真机启动进展 |
| [docs/device-tests/incremental-build-boundaries.md](docs/device-tests/incremental-build-boundaries.md) | 设备测试记录和构建边界 |
| [docs/debugging-playbook.md](docs/debugging-playbook.md) | 真机调试、构建和排错手册 |

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| `board.toml`、`configs/` | 设备身份、组件选择、内核选项 |
| `os-profiles/ios-27.0.1-24A446-v57ap/` | V57AP 系统配置、内核配置片段和 OS 补丁序列 |
| `dts/peridot.dts` | peridot 板级设备树（引用芯片仓库的 `soc:dts/sm8635.dtsi`） |
| `package/` | peridot 板级代码，在构建树中链接为 `kits/peridot/` |
| `drivers/`、`kits/XnuPrelink/` | 修改后的设备组件快照 |
| `patches/xnu/` | 设备 XNU 补丁和诊断补丁 |
| `scripts/`、`tests/peridot/` | 构建、诊断、证据工具和主机测试 |
| `docs/` | 上游关系、设备测试和实现记录 |

## 构建

将本仓库的 `donor/v57ap` 分支、[sypw233/UniXNU](https://github.com/sypw233/UniXNU/tree/peridot/ios27-mainline) 的 `peridot/ios27-mainline` 分支和上述 SoC 仓库放在同一父目录下。[porting.toml](porting.toml) 记录的核心基线为 `aa08dbe50cfdbfb965059b2c9fcb5d433d05a778`。`[package] unixnu` 仅指定路径，构建前需核对检出版本。

[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) 仅作为只读上游，未修改的官方 `main` 无法单独构建完整镜像。构建入口、共享改动边界和组件来源见 [docs/upstreaming.md](docs/upstreaming.md)。

## 上游关系

| 仓库 | 关系与职责 |
| --- | --- |
| [hoshikv/UniXNU-peridot](https://github.com/hoshikv/UniXNU-peridot) | 本项目初版的基础仓库，起始提交为 `110dfa9a209af3580063e200b94cbe6a485bf5b4`。 |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | 官方核心上游，提供构建工具、组件目录、OS profile 和移植规范。 |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `main` | 个人核心 fork 的上游同步分支，不承载 peridot 设备定制。 |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU/tree/peridot/ios27-mainline) `peridot/ios27-mainline` | 提供 D17AP 配置、设备 OS 配置解析、V57AP 策略与回归输入、共享补丁、工具链调整和构建钩子。 |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `peridot/ios27` | 早期 D17AP 阶段的 peridot 分支，保留作参考。 |
| [sypw233/UniXNU-sm8635-common](https://github.com/sypw233/UniXNU-sm8635-common/tree/xnu-43bit) | SM8635 芯片级支持：`configs/sm8635.config`、`dts/sm8635.dtsi`、SoC XNU 补丁与 `kits/Sm8635Platform/`（`xnu-43bit`，代码基线 `7885231`）。 |
| [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) | UEFI 固件上游，提供 peridotPkg 和 DarwinBoot 固件环境。 |

## 致谢

感谢以下项目和贡献者提供构建组件、硬件资料、启动流程研究及图形栈实现。准确的快照来源和固定提交记录在 [docs/upstreaming.md](docs/upstreaming.md)。

| 类别 | 项目 |
| --- | --- |
| UniXNU 构建组件 | [ShengUfs](https://github.com/UniXNU/ShengUfs)、[ShengHidInput](https://github.com/UniXNU/ShengHidInput)、[DarwinBoot](https://github.com/UniXNU/DarwinBoot)、[XnuPrelink](https://github.com/UniXNU/XnuPrelink)、[GopFramebuffer](https://github.com/UniXNU/GopFramebuffer)、[ArmCpu](https://github.com/UniXNU/ArmCpu)、[ArmDTPlatform](https://github.com/UniXNU/ArmDTPlatform)、[SoftwareAES](https://github.com/UniXNU/SoftwareAES)、[QcomGeniSpi](https://github.com/UniXNU/QcomGeniSpi)、[AppleKeyStoreState](https://github.com/UniXNU/AppleKeyStoreState)、[VerifiedRoot](https://github.com/UniXNU/VerifiedRoot)、[RamBlock](https://github.com/UniXNU/RamBlock) |
| GPU 与图形栈 | [Adreno740](https://github.com/UniXNU/Adreno740)、[NativeMetal](https://github.com/UniXNU/NativeMetal)、[Allenwdk/NativeMetal](https://github.com/Allenwdk/NativeMetal)（`feat/a735-bringup`）、[Mesa](https://gitlab.freedesktop.org/mesa/mesa)（由 NativeMetal 构建固定）、[Allenwdk/Adreno735](https://github.com/Allenwdk/Adreno735)、[AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)、[AdrenoFirmware](https://github.com/UniXNU/AdrenoFirmware)、[AdrenoPM4](https://github.com/UniXNU/AdrenoPM4)、[AirNir](https://github.com/UniXNU/AirNir)、[ArmSmmu4K](https://github.com/UniXNU/ArmSmmu4K) |
| 修改组件快照的来源 | [Allenwdk/NativeAdreno](https://github.com/Allenwdk/NativeAdreno)、[Allenwdk/GopFramebuffer](https://github.com/Allenwdk/GopFramebuffer)、[UniXNU/ShengHidInput](https://github.com/UniXNU/ShengHidInput)、[UniXNU/AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)、[UniXNU/XnuPrelink](https://github.com/UniXNU/XnuPrelink)、[UniXNU/DarwinBoot](https://github.com/UniXNU/DarwinBoot) |
| 固件与分析工具 | [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium)、[blacktop/ipsw](https://github.com/blacktop/ipsw)、[Droid-VM/macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) |
| 官方参考设备与文档 | [UniXNU/UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng)、[UniXNU/LLM-Docs](https://github.com/UniXNU/LLM-Docs) |
| peridot 与 SM8635 参考 | [WaLymT/UniXNU-sm8635-common](https://github.com/WaLymT/UniXNU-sm8635-common)、[WaLymT/UniXNU-peridot](https://github.com/WaLymT/UniXNU-peridot)、[hoshikv/xnu-kernel-peridot](https://github.com/hoshikv/xnu-kernel-peridot)、[slayedkaito/xnu-kernel-peridot-amiaxf](https://github.com/slayedkaito/xnu-kernel-peridot-amiaxf)、[Olegu621/xlamiOS-xnu-kernel](https://github.com/Olegu621/xlamiOS-xnu-kernel) |
| 同 SoC 与 Cliffs 参考 | [Echo76945/unixnu-for-muyu](https://github.com/Echo76945/unixnu-for-muyu)、[yehua123-oos/UniXNU-muyu-format2](https://github.com/yehua123-oos/UniXNU-muyu-format2)、[Allenwdk/UniXNU-uke](https://github.com/Allenwdk/UniXNU-uke)、[Allenwdk/UniXNU-sm7675-common](https://github.com/Allenwdk/UniXNU-sm7675-common)、[tattwamashi/UniXNU-braveark](https://github.com/tattwamashi/UniXNU-braveark)、[AodingGHS/UniXNU-chenfeng27](https://github.com/AodingGHS/UniXNU-chenfeng27) |
| Android 与 Linux 硬件资料 | [zeroHYH/muyu-mainline](https://github.com/zeroHYH/muyu-mainline)、[yym108/xiaomi-pad-7-pro-mainline-linux](https://github.com/yym108/xiaomi-pad-7-pro-mainline-linux)、[Sunshow/xiaomi-pad-7-pro-omarchy](https://github.com/Sunshow/xiaomi-pad-7-pro-omarchy)、[LineageOS/android_kernel_xiaomi_sm8635](https://github.com/LineageOS/android_kernel_xiaomi_sm8635)、[OnePlusOSS/android_kernel_oneplus_sm8635](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8635)、[Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common](https://github.com/Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common) |
| GPU 性能与诊断参考 | [iola1999/hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale)、[iola1999/hackios-xnu-kernel](https://github.com/iola1999/hackios-xnu-kernel)、[iola1999/hackios-xnu-userland](https://github.com/iola1999/hackios-xnu-userland)、[none24smu/UniXNU-zeta](https://github.com/none24smu/UniXNU-zeta)、[tycykp/UniXNU-OnePlus-Ace5](https://github.com/tycykp/UniXNU-OnePlus-Ace5)、[Lux12138/unixnu-nabu](https://github.com/Lux12138/unixnu-nabu)、[zzweiqing/UniXNU-nabu](https://github.com/zzweiqing/UniXNU-nabu)、[Trijal08/UniXNU-komodo](https://github.com/Trijal08/UniXNU-komodo)、[mansar1337/UniXNU-vermeer](https://github.com/mansar1337/UniXNU-vermeer)、[yyx2025/UniXNU-vermeer](https://github.com/yyx2025/UniXNU-vermeer) |

上述项目继续遵循各自目录中的许可证和版权声明。本项目采用 [BSD-2-Clause-Patent](LICENSE) 许可证。
