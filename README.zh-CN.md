# UniXNU peridot

[English](README.md)

面向小米 POCO F6 / Redmi Turbo 3（`peridot`，高通 SM8635）的独立 UniXNU 设备仓库。仓库提供板级配置、SM8635/Cliffs 板级 kit 源码、设备补丁、固件集成、诊断工具和适配记录。

当前配置通过 [feeds.toml](feeds.toml) 固定 [UniXNU-sm8550-common](https://github.com/UniXNU/UniXNU-sm8550-common) 的共享 `sm8550` 支持，板级设备树和 kit 代码描述 SM8635。

目标系统：**iOS 27.0.1（`24A446`）**，使用 D17AP arm64e 内核和 ADT ABI，硬件设备树保持 peridot。当前工作限于临时 `fastboot boot` 启动验证和证据采集，尚未验证可用的 iOS 桌面。

## 状态

| 部分 | 状态 | 说明 |
| --- | --- | --- |
| 固件与启动 | 开发中 | 包含 Mu-Silicium peridotPkg 集成、SEC 交接补丁和 DarwinBoot payload 路径。厂商 DXE 归档是本地专有输入。 |
| CPU 与中断 | 开发中 | 已选择 `ArmDTPlatform` 和 `ArmCpu`，启用 `native_cpu_owner`。完整 SMP 验证尚未完成。 |
| 内存与 SMMU | 开发中 | 包含板级 SMMU、LLCC 和 GPU 内存池辅助代码。所有权和 DMA 行为尚未完成验证。 |
| 存储与根卷 | 仅诊断 | 包含源码 UFS 运行时、签名策略头和易失 RAM Data 诊断。OS 与 SystemOS 根卷挂载、根认证和持久 Data 尚未验证。 |
| 显示 | 仅诊断 | 包含 D17AP 24A446 旧显示路径和帧探针。尚未验证桌面呈现。 |
| 输入 | 开发中 | 包含 Goodix Berlin SPI 触控源码和设备探针补丁。尚未验证桌面交互。 |
| GPU | 开发中 | 包含 Adreno 735 GMU、SMMU、电源和内存池 kit 源码。尚未验证 GPU 渲染或 Metal 桌面。 |
| 电源 | 仅诊断 | 只读 EPSS 和 PMGR 注册探针。尚未实现稳压器、DVFS 或休眠。 |
| 网络与蜂窝 | 计划中 | 未选择 Wi-Fi、蓝牙或 modem 支持。 |
| 音频 | 计划中 | 未选择音频 DSP、codec 或路由支持。 |
| 诊断 | 已实现 | 包含严格 Fastboot 会话探针、持久 BootLog 回收、摄像头回退和主机测试。 |

各子系统的权威记录、证据和限制见 [porting.toml](porting.toml)。

## 仓库布局

| 路径 | 内容 |
| --- | --- |
| `board.toml`、`configs/`、`dts/` | 设备身份、组件选择、内核选项、SM8635 DTSI 和 peridot 设备树 |
| `package/` | SM8635 板级 kit、显示、触控、GPU、存储、电源和诊断源码；在组装后的构建树中链接为 `kits/peridot/` |
| `drivers/` | Adreno740、AdrenoMetal、GopFramebuffer 和 DarwinBoot 的 peridot 源码快照，覆盖同名的上游子模块 |
| `kits/XnuPrelink/` | 带 D17AP 24A446 fixture 的 peridot XnuPrelink 源码快照 |
| `patches/xnu/` | 设备 XNU 补丁序列和诊断补丁 |
| `scripts/` | 固件集成、镜像组装、诊断、证据选择和恢复工具 |
| `scripts/policies/ios-27.0.1-24A446/` | 签名策略头和主机验证元数据 |
| `tests/peridot/` | 主机单元测试和源码检查 |
| `docs/upstreaming.md` | 不属于设备仓库的共享改动归属说明 |

## 构建与验证

本仓库采用格式 2 设备模型。命令在与设备仓库并列的 UniXNU 检出中执行。配套的核心检出是个人 fork [sypw233/UniXNU](https://github.com/sypw233/UniXNU) 的 `peridot/ios27` 分支，固定提交 `b9ce261e28fb696816e49a01a4e57ab3ee2cc415`；[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) 始终作为只读上游。该分支提供 iOS 27.0.1 `24A446` arm64e OS profile、共享 `patches/xnu-12377/` 更新、peridot `unixnu` 钩子、Linux/WSL 工具链复用修复和 Mu-Silicium BootShim 打包兼容修复，本仓库提供板级层和修改过的组件快照。

```sh
./unixnu defconfig peridot_defconfig -D ../UniXNU-peridot
./unixnu fetch -D ../UniXNU-peridot
./unixnu status --json -D ../UniXNU-peridot
./unixnu tree -D ../UniXNU-peridot
python3 scripts/porting-record.py check --device ../UniXNU-peridot
```

固定的设备发版入口为：

```sh
scripts/package.sh --dry-run --os ios-27.0.1-24A446 --page-size 4k --gpu-backend m2v
scripts/package.sh --check --os ios-27.0.1-24A446
UNIXNU_UNIQUE_CHIP_ID=00000001 \
scripts/package.sh --os ios-27.0.1-24A446 --page-size 4k --gpu-backend m2v \
  --uefi ../Mu-Silicium --data-ramdisk /path/to/peridot-24A446.dbr --target RELEASE
```

完整命令在最终并列目录的
`../UniXNU/out/peridot/ios-27.0.1-24A446/peridot/` 下生成
`boot/boot.img`、`payload/payload.img`、`kernel/kernel.macho` 和
`package.manifest.json`。`00000001` 是用于可复现主机出包的占位芯片 ID；
生成面向真机的镜像时，需要替换为目标设备真实的 8 位十六进制唯一芯片 ID。
package 工作流执行同一个脚本，只上传保留一天的
Actions artifact。工作流只有仓库只读权限，不创建 GitHub Release。

共享边界、配套核心提交和组件快照来源列在 [docs/upstreaming.md](docs/upstreaming.md)。未修改的官方 `UniXNU/UniXNU` `main` 不包含 peridot 分支改动，无法单独还原完整镜像。

需要准备的本地输入：

- 官方 iOS 27.0.1 `24A446` IPSW 输入。`/chosen/system-volume-auth-blob` 使用官方 `SystemVolume` root-hash 输入中的 208 字节 payload，SHA-256 为 `aee231007968443effb4018000499430ecb1bba9a3f88cf7de6848ccbca5b148`。
- 完整 Mu-Silicium 固件卷需要本地合法取得的厂商 DXE 归档 `scripts/firmware/Binaries/peridot.tar.gz`。该文件由 Git 忽略，并记录在 [proprietary-files.txt](proprietary-files.txt)。
- 准备好的 Mu-Silicium 检出。执行 `scripts/apply-peridot-firmware.py --uefi ../Mu-Silicium` 以写入 peridot 平台描述和 SEC 补丁。
- 通过 `--data-ramdisk` 指定的 peridot Data seed，固定 SHA-256 为 `20539044d8b972f8a1afd83a3a885d01a434a9860218cfb483e561d73660666a`。该 seed 由 Git 忽略，CI 通过短期 Secret 提供。

主机检查：

```sh
python -m unittest discover -s tests/peridot -p 'test_*.py'
```

依赖共享 UniXNU package 或 profile 源码的测试在缺少对应源码时会明确跳过。

## 安全与证据

- 本项目处于临时 `fastboot boot` 验证阶段。不要执行 `fastboot flash`，不要修改 `super`、`userdata` 或 `vbmeta`，不要持久化诊断镜像。
- `fastboot devices` 只证明 USB 枚举成功。可用会话必须由 `scripts/peridot_fastboot.py` 认领标准接口，发送 `getvar:product`，消费响应并收到精确的 `OKAYperidot`。
- 持久 `unixnu` BootLog 在启动前基线、启动 ID、窗口头和解析检查全部通过时作为主要证据。摄像头帧始终保留，完整帧网格和裁剪网格报告保持独立。
- root-hash payload 只是输入检查，不证明个性化 Image4 验证、根卷挂载或桌面启动成功。

完整 Fastboot 故障、证据选择和根认证规则见 [AGENTS.md](AGENTS.md)。

## 项目来源与上游关系

| 仓库 | 与本项目的关系和职责 |
| --- | --- |
| [hoshikv/UniXNU-peridot](https://github.com/hoshikv/UniXNU-peridot) | 本项目初版的基础仓库，初始继承提交为 `110dfa9a209af3580063e200b94cbe6a485bf5b4`。原始仓库同时包含共享 profile、CLI、XNU 补丁和 peridot 板级文件。 |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | 官方核心上游，提供构建工具、组件目录、OS profile 和移植规范。 |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `main` | 个人核心 fork 的官方同步分支，用于拉取并保持 `UniXNU/UniXNU` 上游更新，不承载 peridot 设备定制。 |
| [sypw233/UniXNU](https://github.com/sypw233/UniXNU) `peridot/ios27` | 承载 iOS 27.0.1 `24A446` OS profile、共享 XNU 补丁、Linux/WSL 工具链调整和 peridot 构建钩子。 |
| [Project-Silicium/Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) | 官方 UEFI 固件上游，提供 peridotPkg 和 DarwinBoot 所需的固件环境。 |

整理过程中，本项目遵循 [UniXNU 官方仓库贡献方案](https://unixnu.com/zh/contributing/repository)，将共享改动拆分到个人核心 fork，将板级配置、设备驱动和组件快照保留在独立设备仓库。目录结构、构建入口和仓库职责因此发生了较大变化，继续作为 hoshikv 仓库的直接 fork 已不符合当前仓库布局。完整构建需要同时使用设备仓库和固定的个人核心分支，上游同步和源码归属规则见 [docs/upstreaming.md](docs/upstreaming.md)。

## 致谢

本项目使用或参考了多个 UniXNU 组件、SM8635 设备移植和硬件资料项目。部分项目直接参与构建，部分项目用于核对寄存器、启动流程、兼容补丁、诊断方法或失败边界。

| 类别 | 项目 |
| --- | --- |
| UniXNU 构建组件 | [UniXNU-sm8550-common](https://github.com/UniXNU/UniXNU-sm8550-common)、[ShengUfs](https://github.com/UniXNU/ShengUfs)、[DarwinBoot](https://github.com/UniXNU/DarwinBoot)、[XnuPrelink](https://github.com/UniXNU/XnuPrelink)、[GopFramebuffer](https://github.com/UniXNU/GopFramebuffer)、[ArmCpu](https://github.com/UniXNU/ArmCpu)、[ArmDTPlatform](https://github.com/UniXNU/ArmDTPlatform)、[SoftwareAES](https://github.com/UniXNU/SoftwareAES)、[QcomGeniSpi](https://github.com/UniXNU/QcomGeniSpi)、[AppleKeyStoreState](https://github.com/UniXNU/AppleKeyStoreState)、[VerifiedRoot](https://github.com/UniXNU/VerifiedRoot)、[RamBlock](https://github.com/UniXNU/RamBlock) |
| GPU 组件 | [Adreno740](https://github.com/UniXNU/Adreno740)、[AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)、[AdrenoFirmware](https://github.com/UniXNU/AdrenoFirmware)、[AdrenoPM4](https://github.com/UniXNU/AdrenoPM4)、[AirNir](https://github.com/UniXNU/AirNir)、[ArmSmmu4K](https://github.com/UniXNU/ArmSmmu4K) |
| 修改组件快照的来源 | [Allenwdk/NativeAdreno](https://github.com/Allenwdk/NativeAdreno)、[Allenwdk/GopFramebuffer](https://github.com/Allenwdk/GopFramebuffer)、[UniXNU/AdrenoMetal](https://github.com/UniXNU/AdrenoMetal)、[UniXNU/XnuPrelink](https://github.com/UniXNU/XnuPrelink)、[UniXNU/DarwinBoot](https://github.com/UniXNU/DarwinBoot) |
| peridot 与 SM8635 参考 | [WaLymT/UniXNU-sm8635-common](https://github.com/WaLymT/UniXNU-sm8635-common)、[WaLymT/UniXNU-peridot](https://github.com/WaLymT/UniXNU-peridot)、[hoshikv/xnu-kernel-peridot](https://github.com/hoshikv/xnu-kernel-peridot)、[slayedkaito/xnu-kernel-peridot-amiaxf](https://github.com/slayedkaito/xnu-kernel-peridot-amiaxf)、[Olegu621/xlamiOS-xnu-kernel](https://github.com/Olegu621/xlamiOS-xnu-kernel) |
| 同 SoC、Adreno 735 与 cliffs 参考 | [Echo76945/unixnu-for-muyu](https://github.com/Echo76945/unixnu-for-muyu)、[yehua123-oos/UniXNU-muyu-format2](https://github.com/yehua123-oos/UniXNU-muyu-format2)、[Allenwdk/UniXNU-uke](https://github.com/Allenwdk/UniXNU-uke)、[Allenwdk/Adreno735](https://github.com/Allenwdk/Adreno735)、[Allenwdk/NativeMetal](https://github.com/Allenwdk/NativeMetal)、[Allenwdk/UniXNU-sm7675-common](https://github.com/Allenwdk/UniXNU-sm7675-common)、[tattwamashi/UniXNU-braveark](https://github.com/tattwamashi/UniXNU-braveark)、[AodingGHS/UniXNU-chenfeng27](https://github.com/AodingGHS/UniXNU-chenfeng27) |
| Android 与 Linux 硬件资料 | [zeroHYH/muyu-mainline](https://github.com/zeroHYH/muyu-mainline)、[yym108/xiaomi-pad-7-pro-mainline-linux](https://github.com/yym108/xiaomi-pad-7-pro-mainline-linux)、[Sunshow/xiaomi-pad-7-pro-omarchy](https://github.com/Sunshow/xiaomi-pad-7-pro-omarchy)、[LineageOS/android_kernel_xiaomi_sm8635](https://github.com/LineageOS/android_kernel_xiaomi_sm8635)、[OnePlusOSS/android_kernel_oneplus_sm8635](https://github.com/OnePlusOSS/android_kernel_oneplus_sm8635)、[Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common](https://github.com/Xiaomi-Pad-7-Pro-Resources/android_device_xiaomi_sm8635-common) |
| GPU 性能与诊断参考 | [iola1999/hackios-redmi-k90-annibale](https://github.com/iola1999/hackios-redmi-k90-annibale)、[iola1999/hackios-xnu-kernel](https://github.com/iola1999/hackios-xnu-kernel)、[iola1999/hackios-xnu-userland](https://github.com/iola1999/hackios-xnu-userland)、[none24smu/UniXNU-zeta](https://github.com/none24smu/UniXNU-zeta)、[tycykp/UniXNU-OnePlus-Ace5](https://github.com/tycykp/UniXNU-OnePlus-Ace5)、[Lux12138/unixnu-nabu](https://github.com/Lux12138/unixnu-nabu)、[zzweiqing/UniXNU-nabu](https://github.com/zzweiqing/UniXNU-nabu)、[Trijal08/UniXNU-komodo](https://github.com/Trijal08/UniXNU-komodo)、[mansar1337/UniXNU-vermeer](https://github.com/mansar1337/UniXNU-vermeer)、[yyx2025/UniXNU-vermeer](https://github.com/yyx2025/UniXNU-vermeer) |

上述源码继续遵循各自目录中的许可证和版权声明。设备仓库本身采用 [BSD-2-Clause-Patent](LICENSE) 许可证。

## 开发记录与发布边界

子系统记录维护在 [porting.toml](porting.toml)。通用移植规范见 [UniXNU 设备仓库](https://unixnu.com/zh/porting/device-repository)和[设备适配记录](https://unixnu.com/zh/porting/records)。

构建镜像、release 目录、Apple 输入和厂商固件都由 Git 忽略。CI 只发布短期运行
artifact，不创建 GitHub Release。原始项目要求随源码保留的许可证文件继续保留在对应目录。

采用 [BSD-2-Clause-Patent](LICENSE) 许可证。
