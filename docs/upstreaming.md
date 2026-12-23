# 上游边界、配套核心分支与组件快照

本仓库只发布 peridot 设备层。官方 `UniXNU/UniXNU` 始终作为只读上游，不修改也不推送。peridot 必需的共享改动保存在个人核心 fork `sypw233/UniXNU` 的 `peridot/ios27` 分支，当前固定提交为 `c4fa069eb446fe6b7ae8b3d704bceed696e8dc80`，基于官方 `main` 的 `6a8a3639b16b2bae452034e3701b03d8d9a4b111`。

## 个人核心分支 `sypw233/UniXNU` `peridot/ios27`

以下共享改动不在本设备仓库中，由配套核心检出提供：

- `profiles/os/ios-27.0.1-24A446/`：D17AP ABI 的 arm64e iOS 27 OS profile、配置片段和该 profile 的 XNU 补丁序列。
- `profiles/arch/arm64e/patches/xnu/series` 中的 43 位用户 VA 与共享区条目，以及 `patches/xnu-12377/` 中的共享补丁更新。
- `scripts/unixnu/` 的 peridot 钩子：`bootimg.py` 的 v0 initrd 同步、`devicetree.py` 的 root-hash 输入检查与 `manifest-properties` 替换、`kernel.py` 的 arm64e 工具链参数、`patches.py` 的 Linux peridot 补丁、`payload.py` 的 PMGR 参数与探针选项、`userdata.py` 的布局检查。
- `scripts/linux/` 的 Linux 工具链补丁、`scripts/dual_sys/` 更新和 `package/UniXNPkg/Driver/AdvancedLogDxe/` 通用日志改动。
- `docs/zh/porting/peridot-*.md` 等 peridot 适配文档。

这些改动可以直接使用个人分支，也可以在后续整理后分别回流官方 UniXNU 或对应组件仓库。在回流之前，干净构建必须固定到上述核心提交。

## 组件快照与 SoC 固定

修改过的组件源码以快照形式保存在本仓库，路径优先于核心仓库的同名子模块：

| 设备仓库路径 | 来源与提交 |
| --- | --- |
| `drivers/Adreno740/` | Allenwdk/NativeAdreno `06c4c3a6fb54c528d3af46404232bd00719fdac4` 之上的 peridot 提交 `ca2e6b0b7e9aca731a6e649eb3b6454a5856bdac` |
| `drivers/AdrenoMetal/` | UniXNU/AdrenoMetal `68c292a533f10e10342b73b18da6a78baa68b244` 之上的 peridot 提交 `fb184d517b292021b2543b8b3802cbfd63b32e04` |
| `drivers/GopFramebuffer/` | Allenwdk/GopFramebuffer main `2848d67262707487eabdfc2eca4a84da49348bd2` |
| `drivers/DarwinBoot/` | peridot 源码快照，包含 arm64e v0 MH_FILESET 成员解析修正 |
| `kits/XnuPrelink/` | UniXNU/XnuPrelink 之上的 peridot 提交 `3079fb8429ed301eaa1b77d8d58d2a841be275c3` |

SM8635 目前继续通过 [feeds.toml](../feeds.toml) 固定官方 `UniXNU-sm8550-common` 提交 `a9f45dc60c035084b95463781538380f4c3606c9`。`components.toml` 保持官方目录，不注册新的共享组件；SM8635 板级代码位于本仓库的 `package/`，在构建树中链接为 `kits/peridot/`。

## 不进入公开仓库的输入

- `scripts/firmware/Binaries/peridot.tar.gz` 是本地厂商 DXE 归档，已从仓库排除并写入 `.gitignore`。没有该归档时，`scripts/apply-peridot-firmware.py` 只复制平台描述并打补丁，不会提供缺失的厂商 DXE。
- Apple IPSW、kernelcache、root 镜像、Data seed、厂商固件和真机采集目录都不进入设备仓库。

## 合并后的验证

在配套核心分支检出中执行：

```sh
./unixnu defconfig peridot_defconfig -D ../UniXNU-peridot
./unixnu fetch -D ../UniXNU-peridot
./unixnu status --json -D ../UniXNU-peridot
./unixnu tree -D ../UniXNU-peridot
python3 scripts/porting-record.py check --device ../UniXNU-peridot
```

在得到新的主机和设备结果之前，`porting.toml` 只声明源码实现范围，不把本仓库快照标为 `host-verified` 或 `device-verified`。
