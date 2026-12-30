# peridot 设备仓库约束

本文件适用于整个仓库。先阅读 `README.md`、`docs/upstreaming.md` 和 UniXNU 的 `docs/`。

## 工作区

- 将 `../UniXNU/`（个人核心 fork）、`../UniXNU-sm8635-common/`（SoC 层）和本目录 `../UniXNU-peridot/`（设备层）并列检出。分支和基线见 `docs/upstreaming.md`。
- 官方 `UniXNU/UniXNU` 只作为个人 fork 的只读 `upstream` remote，不在官方仓库工作树开发。
- `scripts/package.sh` 必须与核心仓库 `templates/package.sh` 逐字一致。板级差异只写入 `board.toml`。
- `.github/workflows/package.yml` 只上传短期 Actions artifact，不创建 GitHub Release，不提交 `out/`、`release/` 或 `dist/`。

## 仓库边界

- 板级策略、SM8635/Cliffs 板级代码、设备补丁和适配记录属于本仓库。
- 共享 SoC 操作、可复用驱动、通用 XNU 补丁、CLI 和 OS profile 属于对应的上游仓库。
- 每次修改设备代码时同步更新 `porting.toml` 对应部分的发现或证据，并运行 `scripts/porting-record.py check`。
- 不要提交 Apple IPSW、kernelcache、磁盘镜像、Data seed、厂商固件或其他专有二进制。

## peridot fastboot 故障模式（必须保留）

- `fastboot devices` 只证明 USB 枚举成功，不证明 fastboot 批量端点或控制请求可用。
- 在 `peridot` 上，bootloader 接口返回的 `Too many links`、`no link`、`Status read failed`、`ERROR_GEN_FAILURE`、`ERROR_SEM_TIMEOUT` 和 `EPIPE` 是设备侧 fastboot 批量或控制传输停滞。按传输故障处理，不要解释成连接数限制。
- 停滞的接口可能接受一次 `getvar` 写入，然后不再返回数据。未读取或含义不明确的响应之后不要重发命令。串号出现在列表里不代表会话可用。
- 只有 `scripts/peridot_fastboot.py` 认领标准 fastboot 接口，发送 `getvar:product`，消费响应并收到精确的 `OKAYperidot` 后，会话才可用。任何超时、管道错误、短响应、非预期产品或端点认领失败都记为 `stale-fastboot`。
- `scripts/peridot-timed-test.py` 必须使用同一个 live-session 探针，不得在停滞接口上退回 SDK fastboot 客户端。如果设备已经在 bootloader fastboot，可以在不触发 ADB 重启的情况下继续使用该会话。
- 恢复时先停止所有 fastboot 客户端，再停止 ADB 和诊断客户端。只有知道确切的父 Hub 和端口时，才执行一次软件 Hub 端口循环，并重新验证新的 `OKAYperidot` 探针。若没有出现新的接口，通过已授权的物理执行器长按电源键强制关机，回到 Android 后用 `adb reboot bootloader` 或文档记录的 `fastbootd` 转换重新请求 bootloader fastboot。
- 绝不把 `Too many links` 当作上一条镜像已被接受的证据。在采集目录记录命令、端点状态、探针结果和恢复路径。
- 本仓库处于临时 `fastboot boot` 验证阶段。不要执行 `fastboot flash`，不要修改 `super`、`userdata` 或 `vbmeta`，不要持久化测试镜像。
- 详细证据和命令保存在本地采集目录。采集目录可能包含设备串号、厂商数据或专有镜像，不提交到公开仓库。

## peridot 证据选择（必须保留）

- 测试后从持久 `unixnu` BootLog 回收的日志是主要证据。只有启动前基线、启动 ID、窗口头和解析检查全部通过，报告才可以归属到本轮启动。
- 配置摄像头时保留每轮全部帧。持久日志不可用、陈旧、未变化或无法归属时，用摄像头作为回退；日志为主时仍保留帧供人工回放。
- 需要回退时，如果 `entry.json` 元数据支持，先尝试完整帧网格解码，再尝试旧裁剪路径。两种模式分别保存报告。
- 绝不合并持久日志、完整帧网格和裁剪网格的投票。`evidence.json` 记录选中的主要来源、回退原因以及每个独立的网格尝试。
- 网格解码进程成功只表示解码完成，不独立证明内核故障或 iOS 启动成功。

## peridot iOS 27 根认证输入

- `/chosen/system-volume-auth-blob` 必须是 iOS 27.0.1 `24A446` 官方 `SystemVolume` 的 `*.dmg.root_hash` 输入中的 208 字节 payload。按所选 profile 合并 `board.toml` 后校验 SHA-256。V57AP 从 `os_overrides."ios-27.0.1-24A446-v57ap"` 读取，顶层保留 D17AP 的输入。
- `SystemOS` 的 root-hash payload 是独立输入，不能替代 OS 的 `system-volume-auth-blob`。
- 没有可归属的官方 manifest 或设备观测时，不得发明或注入 `root-snapshot-name`、`boot-nonce`、`apfs-preboot-uuid` 或静态 `boot-manifest-hash`。`BNCH` 只是 AppleImage4 的结构属性，不证明个性化或认证完成。
- 正确来源的 root-hash payload 只是输入检查，不证明密封系统 manifest 传输、个性化 Image4 验证、根卷挂载或桌面启动成功。
