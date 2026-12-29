# 上游边界、配套核心分支与组件快照

本仓库只发布 peridot 设备层. 官方 `UniXNU/UniXNU` 始终作为只读上游, 不修改也不推送. peridot 必需的共享改动保存在个人核心 fork `sypw233/UniXNU` 的 `peridot/ios27-mainline` 分支, 当前固定提交为 `aa08dbe50cfdbfb965059b2c9fcb5d433d05a778`, 基于官方 `upstream/main` `fed8ee0`（里程碑 `m1-mainline-done-20261228`）并承载 V57AP iOS 27 与 SM8635 共享支持. 旧 `peridot/ios27` 分支（`68def626cf189ad04a605302a2a6e4e2bd6ccbc2`）保留为早期 D17AP 适配线.

本地工作区保持三个仓库并列：

```text
F:\other_project\
  UniXNU\                 # sypw233/UniXNU，个人 fork
  UniXNU-sm8635-common\   # 独立 SM8635 芯片仓库，sypw233/UniXNU-sm8635-common
  UniXNU-peridot\         # sypw233/UniXNU-peridot，唯一设备仓库
```

个人 fork 的 `main` 镜像 `UniXNU/UniXNU/main`。设备共享适配主线只提交到
`peridot/ios27-mainline`，不把设备改动写入 `main`；`peridot/ios27` 保留为旧 D17AP 线。

## 个人核心分支 `sypw233/UniXNU` `peridot/ios27-mainline`

以下共享改动不在本设备仓库中，由配套核心检出提供：

- `profiles/os/ios-27.0.1-24A446/` 与 `profiles/os/ios-27.0.1-24A446-v57ap/`：D17AP ABI 与 V57AP（`iPhone18,3` donor）ABI 的 arm64e iOS 27 OS profile、配置片段和对应 XNU 补丁序列；`peridot` 当前通过 `board.toml` 选择 `ios-27.0.1-24A446-v57ap`（原生 16 KiB 页表）。
- `profiles/arch/arm64e/patches/xnu/series` 中的 43 位用户 VA 与共享区条目，以及 `patches/xnu-12377/` 中的共享补丁更新。
- `scripts/unixnu/` 的 peridot 钩子：`bootimg.py` 的 v0 initrd 同步、`devicetree.py` 的 root-hash 输入检查与 `manifest-properties` 替换、`kernel.py` 的 arm64e 工具链参数、`patches.py` 的 Linux peridot 补丁、`payload.py` 的 PMGR 参数与探针选项、`userdata.py` 的布局检查。
- `scripts/linux/` 的 Linux 工具链补丁、`scripts/dual_sys/` 更新和 `package/UniXNPkg/Driver/AdvancedLogDxe/` 通用日志改动。
- `UNIXNU_XCRUN`、`UNIXNU_PLUTIL` 和 `UNIXNU_CODESIGN` 覆盖，使 Linux/WSL 可以在没有 `/usr/bin` 写权限时使用仓库内 shim。
- `docs/zh/porting/peridot-*.md` 等 peridot 适配文档。

这些改动可以直接使用个人分支，也可以在后续整理后分别回流官方 UniXNU 或对应组件仓库。在回流之前，干净构建必须固定到上述核心提交。

核心 fork 的 `.gitmodules` 已将全部 23 个子模块指向官方 `UniXNU/*` 仓库（与 `upstream/main` 对齐）；peridot 修改过的组件以本设备仓库 `drivers/` 与 `kits/` 下的快照覆盖，不改核心 fork 的子模块 URL。

GitHub Actions 的 Porting record 校验不调用官方可复用工作流：官方工作流固定检出 `UniXNU/UniXNU@main`，其 `components.toml` 尚未包含 `Sm8635Platform`，会报 `unknown component Sm8635Platform`。`.github/workflows/porting-record.yml` 仍检出固定提交 `68def626cf189ad04a605302a2a6e4e2bd6ccbc2` 的 `sypw233/UniXNU` 作为校验脚本与组件目录来源；更新核心固定提交时同步修改该 `ref`。上游合并 `Sm8635Platform` 后可改回官方可复用工作流。

## 同步官方上游

在个人核心检出目录执行：

```sh
git switch main
git fetch upstream
git merge --ff-only upstream/main
git push origin main

git switch peridot/ios27-mainline
git merge main
```

解决共享接口冲突并运行核心测试后推送 `peridot/ios27-mainline`。设备仓库通过
`[package] unixnu` 和 CI 的 `core_ref` 选择该分支；发版记录固定到验证过的完整提交。

## 组件快照与 SoC 固定

修改过的组件源码以快照形式保存在本仓库，路径优先于核心仓库的同名子模块：

| 设备仓库路径 | 来源与提交 |
| --- | --- |
| `drivers/Adreno735/` | Allenwdk/NativeAdreno `06c4c3a6fb54c528d3af46404232bd00719fdac4` 之上的 peridot 提交 `ca2e6b0b7e9aca731a6e649eb3b6454a5856bdac` |
| `drivers/AdrenoMetal/` | UniXNU/AdrenoMetal `68c292a533f10e10342b73b18da6a78baa68b244` 之上的 peridot 提交 `fb184d517b292021b2543b8b3802cbfd63b32e04` |
| `drivers/GopFramebuffer/` | Allenwdk/GopFramebuffer main `2848d67262707487eabdfc2eca4a84da49348bd2` |
| `drivers/ShengHidInput/` | UniXNU/ShengHidInput `d28309218dc11839d1478d384dcc5bdfc5d3563c` 之上的 peridot D17AP 24A446 arm64e ABI 适配快照 |
| `drivers/DarwinBoot/` | peridot 源码快照，包含 arm64e v0 MH_FILESET 成员解析修正 |
| `kits/XnuPrelink/` | UniXNU/XnuPrelink `0ac4483f0ae82dda136c6fb831e43ddeb7924c30`，另保留 D17AP 与 V57AP `24A446` fixtures |

SM8635 芯片级支持已拆分到独立仓库 [`sypw233/UniXNU-sm8635-common`](https://github.com/sypw233/UniXNU-sm8635-common)（`main` 固定提交 `54435c971e47e7cd53ca4511a7c4a03cae93d5be`），不再复用或覆盖 SM8550 的共享目录。该仓库拥有：

- `configs/sm8635.config`：SM8635 内核配置片段。
- `dts/sm8635.dtsi`：SM8635 CPU、GIC、timer、UFS、GPU、GMU 与 SMMU 硬件描述；peridot 设备树通过 `soc:dts` 引用。
- `patches/xnu/series` 与 `patches/xnu-12377/series`：SM8635 的 8 核 SMP 与 PMGR 电源补丁。
- `kits/Sm8635Platform/`：SM8635 的 `ShengGmu*`、`ShengGpuSmmu*` 和 `Sm7675Llcc.h`，在构建树中链接为 `kits/Sm8635Platform/`，由核心目录的 `Sm8635Platform` 组件选择。

`feeds.toml` 当前通过相邻本地源 `../UniXNU-sm8635-common` 引用该仓库以便离线构建；改为远程源时把 `local` 换成 `git = "https://github.com/sypw233/UniXNU-sm8635-common.git"` 与 `commit = "54435c971e47e7cd53ca4511a7c4a03cae93d5be"`（核心仓库 `components.toml` 的 `Sm8635Platform` 组件已固定到该提交）。`board.toml` 使用 `soc_source = "sm8635"`，`components.toml` 注册 `Sm8635Platform`，peridot `package/` 只保留设备板级代码与诊断工具。

## 不进入公开仓库的输入

- `scripts/firmware/Binaries/peridot.tar.gz` 是本地厂商 DXE 归档，已从仓库排除并写入 `.gitignore`。没有该归档时，`scripts/apply-peridot-firmware.py` 只复制平台描述并打补丁，不会提供缺失的厂商 DXE。
- Apple IPSW、kernelcache、root 镜像、Data seed、厂商固件和真机采集目录都不进入设备仓库。

## 发版与仓库边界

- `scripts/package.sh` 必须与核心仓库 `templates/package.sh` 逐字一致，板级差异只写入 `board.toml`。
- `.github/workflows/package.yml` 只上传短期 Actions artifact，不创建 GitHub Release，不提交 `out/`、`release/`、`dist/` 或构建镜像。
- 工作流从 `sypw233/UniXNU` 的 `peridot/ios27` 检出共享适配（可通过 `core_ref` 覆盖为 `peridot/ios27-mainline`），从官方 `Project-Silicium/Mu-Silicium` 固定固件提交。
- 厂商 DXE 归档和本地 Data seed 分别通过仓库 Secret `PERIDOT_VENDOR_ARCHIVE_URL`、`PERIDOT_DATA_SEED_URL` 在运行时下载并校验 SHA-256。归档和 Apple 输入都不进入公开仓库。
- 远程 `LICENSE` 和组件快照附带的许可证是源码再分发所必需的文件，不属于发布的二进制素材。

## 合并后的验证

在配套核心分支检出中执行：

```sh
./unixnu defconfig peridot_defconfig -D ../UniXNU-peridot
./unixnu fetch -D ../UniXNU-peridot
./unixnu status --json -D ../UniXNU-peridot
./unixnu tree -D ../UniXNU-peridot
python3 scripts/porting-record.py check --device ../UniXNU-peridot
scripts/package.sh --check --os ios-27.0.1-24A446-v57ap
scripts/package.sh --os ios-27.0.1-24A446-v57ap --page-size 16k --gpu-backend native --uefi ../Mu-Silicium
```

在得到新的主机和设备结果之前，`porting.toml` 只声明源码实现范围，不把本仓库快照标为 `host-verified` 或 `device-verified`。
