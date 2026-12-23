# 上游边界与构建依赖

本仓库只发布 peridot 设备层。以下共享改动仍留在开发检出 `peridot-ios27`，在合并进对应的 UniXNU、组件或 SoC 仓库前，不能把本仓库单独当作完整可构建的发行包。

## UniXNU 共享部分

- `profiles/os/ios-27.0.1-24A446/`：D17AP ABI 的 arm64e OS profile，以及该 profile 引用的 XNU 补丁序列。
- `profiles/arch/arm64e/patches/xnu/series` 和 `patches/xnu-12377/` 中的共享补丁更新，例如 Darwin 26 KPI、4 KiB 共享区、用户页映射和 PMGR 路径。
- `scripts/unixnu/devicetree.py` 与 `scripts/unixnu/payload.py` 等 CLI 逻辑。设备仓库的 `scripts/` 只在组装后的构建树中覆盖脚本，不能替换 `unixnu` 命令自身。
- `components.toml` 的组件版本更新和共享目录注册。设备仓库的 `[components].include` 只使用官方目录中已有的名称；SM8635 板级代码由 `package/` 和 `kits/peridot/` 提供。
- 通用 UEFI `package/` 中的诊断和日志改动。属于通用能力的部分应回流 UniXNU，板级专用副本才保留在设备 `package/`。

## 组件与固件部分

- `drivers/Adreno740`、`drivers/AdrenoMetal`、`drivers/GopFramebuffer` 和 `kits/XnuPrelink` 的开发提交需要推送到各自的组件仓库，并由 `feeds.toml` 或 `components.toml` 固定完整提交。
- `scripts/firmware/Binaries/peridot.tar.gz` 是本地厂商 DXE 归档，已从新仓库排除并写入 `.gitignore`。没有该归档时，`scripts/apply-peridot-firmware.py` 只复制平台描述并打补丁，不会提供缺失的厂商 DXE。
- Apple IPSW、kernelcache、root 镜像、Data seed 和真机采集目录都不进入设备仓库。

## 合并后的验证

共享改动进入官方仓库后，按顺序执行：

```sh
./unixnu defconfig peridot_defconfig -D ../UniXNU-peridot
./unixnu fetch -D ../UniXNU-peridot
./unixnu status --json -D ../UniXNU-peridot
./unixnu tree -D ../UniXNU-peridot
python3 scripts/porting-record.py check --device ../UniXNU-peridot
```

在得到新的主机和设备结果之前，`porting.toml` 只声明源码实现范围，不把本仓库快照标为 `host-verified` 或 `device-verified`。
