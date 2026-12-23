# UniXNU-peridot

Xiaomi Poco F6 / Redmi Turbo 3（`peridot`，SM8635）的 UniXNU 设备仓库。它保存板级配置、SM8635/Cliffs 板级代码、补丁、固件集成输入、诊断脚本和适配记录。

## 当前状态

本仓库是从正在进行的 iOS 27.0.1（24A446）临时 `fastboot boot` 验证中整理出的设备层快照。尚未验证可用的 iOS 桌面。最近的持久 BootLog 只支持到部分 `launchd` 启动任务，`backboardd` 和 `SpringBoard` 尚未观察到；日志写入、panic 提交和自动复位仍有未解决的问题。

构建与测试约束：

- 只允许临时 `fastboot boot`。不要执行 `fastboot flash`，不要修改 `super`、`userdata` 或 `vbmeta`，不要持久化测试镜像。
- Fastboot 会话必须由 `scripts/peridot_fastboot.py` 认领标准接口，发送一次 `getvar:product`，消费响应并收到精确的 `OKAYperidot`。任何超时、管道错误、短响应、错误产品或接口认领失败都记为 `stale-fastboot`。
- `/chosen/system-volume-auth-blob` 使用官方 24A446 `SystemVolume` root-hash payload，长度为 208 字节，SHA-256 为 `aee231007968443effb4018000499430ecb1bba9a3f88cf7de6848ccbca5b148`。这是输入检查，不是根卷挂载或桌面启动证据。
- 厂商 DXE 二进制归档不进入 Git。按 `proprietary-files.txt` 在本地准备。

## 仓库边界

本仓库拥有：

- `board.toml`、`configs/`、`dts/`
- `kits/peridot/` 与 `package/` 中的板级 kit 源码
- `patches/xnu/series` 及其设备补丁
- `scripts/` 中的 peridot 构建、诊断、取证和恢复工具
- `scripts/policies/ios-27.0.1-24A446/` 中的签名策略头与验证元数据
- `tests/peridot/` 和 `porting.toml`

仍然属于共享仓库的改动见 [docs/upstreaming.md](docs/upstreaming.md)。当前开发分支还依赖尚未合并的 `ios-27.0.1-24A446` OS profile、组件目录更新和部分 `scripts/unixnu/` 改动。因此，用未修改的官方 `UniXNU` main 直接执行 `./unixnu defconfig peridot_defconfig -D ../UniXNU-peridot` 目前不能还原整套构建。这些共享改动合并前，完整构建使用原来的开发检出 `peridot-ios27`。

## 检查适配记录

在官方 `UniXNU` 检出中执行：

```sh
python3 scripts/porting-record.py check --device ../UniXNU-peridot
```

记录字段见[设备适配记录](https://unixnu.com/zh/porting/records)，设备仓库约定见[设备仓库](https://unixnu.com/zh/porting/device-repository)。发布后，官方目录工作流会按固定提交读取根目录的 `board.toml` 和 `porting.toml`，生成设备页。

## 来源与许可

板级工作从本地 `peridot-ios27` 的 `peridot/ios27` 分支整理而来，原工作树保持不变。仓库许可见 `LICENSE`。
