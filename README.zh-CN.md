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

本仓库采用格式 2 设备模型。命令在与设备仓库并列的 UniXNU 检出中执行。配套的核心检出是个人 fork [sypw233/UniXNU](https://github.com/sypw233/UniXNU) 的 `peridot/ios27` 分支，固定提交 `c4fa069eb446fe6b7ae8b3d704bceed696e8dc80`；[UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) 始终作为只读上游。该分支提供 iOS 27.0.1 `24A446` arm64e OS profile、共享 `patches/xnu-12377/` 更新和 peridot `unixnu` 钩子，本仓库提供板级层和修改过的组件快照。

```sh
./unixnu defconfig peridot_defconfig -D ../UniXNU-peridot
./unixnu fetch -D ../UniXNU-peridot
./unixnu status --json -D ../UniXNU-peridot
./unixnu tree -D ../UniXNU-peridot
python3 scripts/porting-record.py check --device ../UniXNU-peridot
```

共享边界、配套核心提交和组件快照来源列在 [docs/upstreaming.md](docs/upstreaming.md)。未修改的官方 `UniXNU/UniXNU` `main` 不包含 peridot 分支改动，无法单独还原完整镜像。

需要准备的本地输入：

- 官方 iOS 27.0.1 `24A446` IPSW 输入。`/chosen/system-volume-auth-blob` 使用官方 `SystemVolume` root-hash 输入中的 208 字节 payload，SHA-256 为 `aee231007968443effb4018000499430ecb1bba9a3f88cf7de6848ccbca5b148`。
- 完整 Mu-Silicium 固件卷需要本地合法取得的厂商 DXE 归档 `scripts/firmware/Binaries/peridot.tar.gz`。该文件由 Git 忽略，并记录在 [proprietary-files.txt](proprietary-files.txt)。
- 准备好的 Mu-Silicium 检出。执行 `scripts/apply-peridot-firmware.py --uefi ../Mu-Silicium` 以写入 peridot 平台描述和 SEC 补丁。

主机检查：

```sh
python -m pytest -q tests/peridot
```

依赖共享 UniXNU package 或 profile 源码的测试在缺少对应源码时会明确跳过。

## 安全与证据

- 本项目处于临时 `fastboot boot` 验证阶段。不要执行 `fastboot flash`，不要修改 `super`、`userdata` 或 `vbmeta`，不要持久化诊断镜像。
- `fastboot devices` 只证明 USB 枚举成功。可用会话必须由 `scripts/peridot_fastboot.py` 认领标准接口，发送 `getvar:product`，消费响应并收到精确的 `OKAYperidot`。
- 持久 `unixnu` BootLog 在启动前基线、启动 ID、窗口头和解析检查全部通过时作为主要证据。摄像头帧始终保留，完整帧网格和裁剪网格报告保持独立。
- root-hash payload 只是输入检查，不证明个性化 Image4 验证、根卷挂载或桌面启动成功。

完整 Fastboot 故障、证据选择和根认证规则见 [AGENTS.md](AGENTS.md)。

## 开发记录与许可证

子系统记录维护在 [porting.toml](porting.toml)。通用移植规范见 [UniXNU 设备仓库](https://unixnu.com/zh/porting/device-repository)和[设备适配记录](https://unixnu.com/zh/porting/records)。

采用 [BSD-2-Clause-Patent](LICENSE) 许可证。
