# UniXNU peridot

[English](README.en.md)

`peridot` 的独立 UniXNU 设备仓库，目标设备为小米 POCO F6 / Redmi Turbo 3（高通 SM8635，代号 `peridot`）。仓库包含板级配置、SM8635/Cliffs 板级代码、设备补丁、修改后的组件快照、诊断工具和适配记录。

当前配置使用 [UniXNU-sm8550-common](https://github.com/UniXNU/UniXNU-sm8550-common) 提供的共享 `sm8550` 支持，版本固定在 [feeds.toml](feeds.toml)。设备树和板级代码按 SM8635 描述。

目标系统为 **iOS 27.0.1（`24A446`）**，使用 D17AP arm64e 内核和 ADT ABI，硬件设备树保持 peridot。

## 当前进度

| 部分 | 状态 | 说明 |
| --- | --- | --- |
| 固件与启动 | 开发中 | 临时启动镜像可以到达早期启动、launchd、backboardd 和 SpringBoard。 |
| CPU 与中断 | 开发中 | 已选择 `ArmDTPlatform` 和 `ArmCpu`，完整 SMP 验证尚未完成。 |
| 内存与 SMMU | 开发中 | 包含板级 SMMU、LLCC 和 GPU 内存池代码，所有权和 DMA 行为尚未验证。 |
| 存储与根卷 | 开发中 | 只读源根卷可以进入用户态；Apple 根认证、个性化 Image4 验证、持久 Data 和可写根卷尚未验证。 |
| 显示 | 仅诊断 | D17AP 24A446 旧显示路径已到达 `CAWindowServer` 显示枚举和 `CAMetalContextCreate`，尚未完成渲染交接和桌面呈现。 |
| 输入 | 开发中 | 包含 Goodix Berlin SPI 触控源码和设备探针补丁，桌面交互尚未验证。 |
| GPU | 开发中 | 真机已验证 Adreno 735 GMU CP 初始化、`CP_MEM_WRITE`、scratch 上传、ZAP 初始化和 secure-mode fence。Metal 发布和渲染尚未验证。 |
| 电源 | 仅诊断 | 包含只读 EPSS 和 PMGR 注册探针，尚未实现稳压器、DVFS 或休眠。 |
| 网络与蜂窝 | 计划中 | 未选择 Wi-Fi、蓝牙或 modem 支持。 |
| 音频 | 计划中 | 未选择音频 DSP、codec 或路由支持。 |
| 诊断 | 已实现 | 包含 Fastboot 会话探针、持久 BootLog 回收、摄像头回退和主机测试。 |

截至 2026-12-25，临时启动已验证 GMU 命令提交和 ZAP 初始化，但尚未发布 Metal accelerator，也没有进入可用的 iOS 桌面。

各部分的权威记录、证据和限制以 [porting.toml](porting.toml) 为准。

## 文档

| 文档 | 内容 |
| --- | --- |
| [porting.toml](porting.toml) | 子系统状态、证据和限制 |
| [AGENTS.md](AGENTS.md) | Fastboot、证据选择和根认证规则 |
| [docs/upstreaming.md](docs/upstreaming.md) | 共享改动边界和组件来源 |
| [docs/device-tests/native-metal-v2-addon.md](docs/device-tests/native-metal-v2-addon.md) | GPU 和 Metal 进展 |
| [docs/device-tests/incremental-build-boundaries.md](docs/device-tests/incremental-build-boundaries.md) | 设备测试记录和构建边界 |

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| `board.toml`、`configs/`、`dts/` | 设备身份、组件选择、内核选项和设备树 |
| `package/` | SM8635 板级代码，在构建树中链接为 `kits/peridot/` |
| `drivers/`、`kits/XnuPrelink/` | 修改后的设备组件快照 |
| `patches/xnu/` | 设备 XNU 补丁和诊断补丁 |
| `scripts/`、`tests/peridot/` | 构建、诊断、证据工具和主机测试 |
| `docs/` | 上游关系、设备测试和实现记录 |

## 构建

完整构建需要同时使用本仓库和配套核心仓库 [sypw233/UniXNU](https://github.com/sypw233/UniXNU) 的 `peridot/ios27` 分支, 当前固定提交为 `5b749c712a840b417ff5311be1eb8258d9e92029`.

[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) 仅作为只读上游，未修改的官方 `main` 无法单独构建完整镜像。构建入口、共享改动边界和组件来源见 [docs/upstreaming.md](docs/upstreaming.md)。

## 上游关系

| 仓库 | 关系与职责 |
| --- | --- |
| [hoshikv/UniXNU-peridot](https://github.com/hoshikv/UniXNU-peridot) | 本项目初版的基础仓库，起始提交为 `110dfa9a209af3580063e200b94cbe6a485bf5b4`。 |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | 官方核心上游，提供构建工具、组件目录、OS profile 和移植规范。 |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `main` | 个人核心 fork 的上游同步分支，不承载 peridot 设备定制。 |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `peridot/ios27` | 承载 peridot 所需的 OS profile、共享补丁、工具链调整和构建钩子。 |
| [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) | UEFI 固件上游，提供 peridotPkg 和 DarwinBoot 固件环境。 |

## 致谢

感谢以下项目和贡献者提供构建组件、硬件资料、启动流程研究及图形栈实现。准确的快照来源和固定提交记录在 [docs/upstreaming.md](docs/upstreaming.md)。

| 类别 | 项目 |
| --- | --- |
| UniXNU 构建组件 | [UniXNU-sm8550-common](https://github.com/UniXNU/UniXNU-sm8550-common)、[ShengUfs](https://github.com/UniXNU/ShengUfs)、[DarwinBoot](https://github.com/UniXNU/DarwinBoot)、[XnuPrelink](https://github.com/UniXNU/XnuPrelink)、[GopFramebuffer](https://github.com/UniXNU/GopFramebuffer)、[ArmCpu](https://github.com/UniXNU/ArmCpu)、[ArmDTPlatform](https://github.com/UniXNU/ArmDTPlatform)、[SoftwareAES](https://github.com/UniXNU/SoftwareAES)、[QcomGeniSpi](https://github.com/UniXNU/QcomGeniSpi)、[AppleKeyStoreState](https://github.com/UniXNU/AppleKeyStoreState)、[VerifiedRoot](https://github.com/UniXNU/VerifiedRoot)、[RamBlock](https://github.com/UniXNU/RamBlock) |
| GPU 组件 | [Adreno740](https://github.com/UniXNU/Adreno740)、[AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)、[AdrenoFirmware](https://github.com/UniXNU/AdrenoFirmware)、[AdrenoPM4](https://github.com/UniXNU/AdrenoPM4)、[AirNir](https://github.com/UniXNU/AirNir)、[ArmSmmu4K](https://github.com/UniXNU/ArmSmmu4K) |
| 修改组件快照的来源 | [Allenwdk/NativeAdreno](https://github.com/Allenwdk/NativeAdreno)、[Allenwdk/GopFramebuffer](https://github.com/Allenwdk/GopFramebuffer)、[UniXNU/AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)、[UniXNU/XnuPrelink](https://github.com/UniXNU/XnuPrelink)、[UniXNU/DarwinBoot](https://github.com/UniXNU/DarwinBoot) |
| NativeMetal 实验路径 | [Allenwdk/NativeMetal](https://github.com/Allenwdk/NativeMetal)（`feat/a735-bringup`）、[Mesa](https://gitlab.freedesktop.org/mesa/mesa)（由 NativeMetal 构建固定）、[Allenwdk/Adreno735](https://github.com/Allenwdk/Adreno735) |
| 固件环境 | [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) |
| peridot 与 SM8635 参考 | [WaLymT/UniXNU-sm8635-common](https://github.com/WaLymT/UniXNU-sm8635-common)、[WaLymT/UniXNU-peridot](https://github.com/WaLymT/UniXNU-peridot)、[hoshikv/xnu-kernel-peridot](https://github.com/hoshikv/xnu-kernel-peridot)、[slayedkaito/xnu-kernel-peridot-amiaxf](https://github.com/slayedkaito/xnu-kernel-peridot-amiaxf)、[Olegu621/xlamiOS-xnu-kernel](https://github.com/Olegu621/xlamiOS-xnu-kernel) |
| 同 SoC 与 Cliffs 参考 | [Echo76945/unixnu-for-muyu](https://github.com/Echo76945/unixnu-for-muyu)、[yehua123-oos/UniXNU-muyu-format2](https://github.com/yehua123-oos/UniXNU-muyu-format2)、[Allenwdk/UniXNU-uke](https://github.com/Allenwdk/UniXNU-uke)、[Allenwdk/UniXNU-sm7675-common](https://github.com/Allenwdk/UniXNU-sm7675-common)、[tattwamashi/UniXNU-braveark](https://github.com/tattwamashi/UniXNU-braveark)、[AodingGHS/UniXNU-chenfeng27](https://github.com/AodingGHS/UniXNU-chenfeng27) |
| Android 与 Linux 硬件资料 | [zeroHYH/muyu-mainline](https://github.com/zeroHYH/muyu-mainline)、[yym108/xiaomi-pad-7-pro-mainline-linux](https://github.com/yym108/xiaomi-pad-7-pro-mainline-linux)、[Sunshow/xiaomi-pad-7-pro-omarchy](https://github.com/Sunshow/xiaomi-pad-7-pro-omarchy)、[LineageOS/android_kernel_xiaomi_sm8635](https://github.com/LineageOS/android_kernel_xiaomi_sm8635)、[OnePlusOSS/android_kernel_oneplus_sm8635](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8635)、[Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common](https://github.com/Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common) |
| GPU 性能与诊断参考 | [iola1999/hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale)、[iola1999/hackios-xnu-kernel](https://github.com/iola1999/hackios-xnu-kernel)、[iola1999/hackios-xnu-userland](https://github.com/iola1999/hackios-xnu-userland)、[none24smu/UniXNU-zeta](https://github.com/none24smu/UniXNU-zeta)、[tycykp/UniXNU-OnePlus-Ace5](https://github.com/tycykp/UniXNU-OnePlus-Ace5)、[Lux12138/unixnu-nabu](https://github.com/Lux12138/unixnu-nabu)、[zzweiqing/UniXNU-nabu](https://github.com/zzweiqing/UniXNU-nabu)、[Trijal08/UniXNU-komodo](https://github.com/Trijal08/UniXNU-komodo)、[mansar1337/UniXNU-vermeer](https://github.com/mansar1337/UniXNU-vermeer)、[yyx2025/UniXNU-vermeer](https://github.com/yyx2025/UniXNU-vermeer) |

上述项目继续遵循各自目录中的许可证和版权声明。本项目采用 [BSD-2-Clause-Patent](LICENSE) 许可证。
