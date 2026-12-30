# 上游边界、配套核心分支与组件快照

本仓库的 `donor/v57ap` 分支发布 peridot 设备层。官方 `UniXNU/UniXNU` 是只读上游。配套核心为个人 fork `sypw233/UniXNU` 的 `peridot/ios27-mainline` 分支，[porting.toml](../porting.toml) 记录的核心基线是 `aa08dbe50cfdbfb965059b2c9fcb5d433d05a778`，基于官方 `upstream/main` 的 `fed8ee0`（里程碑 `m1-mainline-done-20261228`）。旧 `peridot/ios27` 分支保留作 D17AP 参考。

本地工作区保持三个仓库并列：

```text
<workspace>/
  UniXNU/                 # sypw233/UniXNU，peridot/ios27-mainline
  UniXNU-sm8635-common/   # sypw233/UniXNU-sm8635-common，xnu-43bit
  UniXNU-peridot/         # sypw233/UniXNU-peridot，donor/v57ap
```

个人 fork 的 `main` 镜像 `UniXNU/UniXNU/main`。设备共享适配主线只提交到
`peridot/ios27-mainline`，不把设备改动写入 `main`；`peridot/ios27` 保留为旧 D17AP 线。

## 个人核心分支 `sypw233/UniXNU` `peridot/ios27-mainline`

以下共享改动不在本设备仓库中，由配套核心检出提供：

- `profiles/os/ios-27.0.1-24A446/` 提供 D17AP 系统配置。核心的 `scripts/unixnu/profiles.py` 先查找 `profiles/os/`，缺少同名目录时再读设备仓库的 `os-profiles/`。当前 `board.toml` 选择设备仓库中的 [V57AP 配置](../os-profiles/ios-27.0.1-24A446-v57ap/profile.toml)（`iPhone18,3`，原生 16 KiB 页表）。
- `profiles/arch/arm64e/patches/xnu/series` 和 `patches/xnu-12377/` 提供共享补丁。SM8635 的 43 位用户 VA 和共享区补丁由 SoC 层提供。
- `scripts/unixnu/` 的 peridot 钩子：`bootimg.py` 的 v0 initrd 同步、`devicetree.py` 的 root-hash 输入检查与 `manifest-properties` 替换、`kernel.py` 的 arm64e 工具链参数、`patches.py` 的 Linux peridot 补丁、`payload.py` 的 PMGR 参数与探针选项、`userdata.py` 的布局检查。
- `scripts/linux/` 的 Linux 工具链补丁、`scripts/dual_sys/` 更新和 `package/UniXNUPkg/Driver/AdvancedLogDxe/` 通用日志改动。
- `UNIXNU_XCRUN`、`UNIXNU_PLUTIL` 和 `UNIXNU_CODESIGN` 覆盖，使 Linux/WSL 可以在没有 `/usr/bin` 写权限时使用仓库内 shim。
- `docs/zh/porting/peridot-*.md` 等 peridot 适配文档。

复现已记录的构建时按完整提交核对各仓源码。后续可将共享改动分别提交给对应上游。

核心 fork 的 `.gitmodules` 已将全部 23 个子模块指向官方 `UniXNU/*` 仓库（与 `upstream/main` 对齐）；peridot 修改过的组件以本设备仓库 `drivers/` 与 `kits/` 下的快照覆盖，不改核心 fork 的子模块 URL。

[设备记录校验](../.github/workflows/porting-record.yml)单独检出 `sypw233/UniXNU` 的 `68def626cf189ad04a605302a2a6e4e2bd6ccbc2`，使用其中的检查脚本和组件目录。这个提交只用于该工作流，独立于本地构建基线。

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

解决共享接口冲突并运行核心测试后推送 `peridot/ios27-mainline`。`[package] unixnu = "../UniXNU"` 只指定本地路径，分支取决于实际检出。打包工作流通过 `core_ref` 单独选择核心版本。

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

[`sypw233/UniXNU-sm8635-common`](https://github.com/sypw233/UniXNU-sm8635-common/tree/xnu-43bit) 的 `xnu-43bit` 分支提供以下文件。配套源码基线为 `78852315103226a5336a27881dbcfe9a038ac07d`。

- `configs/sm8635.config`：SM8635 内核配置片段。
- `dts/sm8635.dtsi`：SM8635 CPU、GIC、timer、UFS、GPU、GMU 与 SMMU 硬件描述；peridot 设备树通过 `soc:dts` 引用。
- `patches/xnu/series` 包含电源和 SMP 补丁。peridot 在 `[kernel] patch_series` 中选择 `soc:patches/xnu-12377/series`，另有 `native-pac-shared-region.patch`、`native-pac-user-43bit.patch` 和 `peridot-set-tcr-43bit.patch`。
- `kits/Sm8635Platform/`：SM8635 的 `ShengGmu*`、`ShengGpuSmmu*` 和 `Sm7675Llcc.h`，在构建树中链接为 `kits/Sm8635Platform/`，由核心目录的 `Sm8635Platform` 组件选择。

[feeds.toml](../feeds.toml) 将 `sm8635` 指向本地 `../UniXNU-sm8635-common`。`unixnu.lock` 不记录本地源，`soc.toml` 的 `[components.replace]` 将 `Adreno740` 和 `Sm8550Platform` 分别映射到 `Adreno735` 和 `Sm8635Platform`。`feeds.toml` 注释和核心 `components.toml` 仍提到 `54435c9`。该旧提交没有上述三项补丁和组件替换。以 `unixnu status --json` 的 `profiles.soc`、`modules` 和 `patch_order` 核对实际输入。

## 不进入公开仓库的输入

- `scripts/firmware/Binaries/peridot.tar.gz` 是本地厂商 DXE 归档，已从仓库排除并写入 `.gitignore`。没有该归档时，`scripts/apply-peridot-firmware.py` 只复制平台描述并打补丁，不会提供缺失的厂商 DXE。
- Apple IPSW、kernelcache、root 镜像、Data seed、厂商固件和真机采集目录都不进入设备仓库。

## 发版与仓库边界

- `scripts/package.sh` 必须与核心仓库 `templates/package.sh` 逐字一致，板级差异只写入 `board.toml`。
- `.github/workflows/package.yml` 只上传短期 Actions artifact，不创建 GitHub Release，不提交 `out/`、`release/`、`dist/` 或构建镜像。
- [打包工作流](../.github/workflows/package.yml)默认选择 `peridot/ios27`，传入 `--os ios-27.0.1-24A446 --page-size 4k --gpu-backend m2v`，也没有检出同级 SoC 仓库。在当前设备分支上按这些参数执行 `--dry-run` 会因缺少 `configs/peridot_4k_defconfig` 退出。单独覆盖 `core_ref` 无法复现 V57AP 构建。
- 厂商 DXE 归档和本地 Data seed 分别通过仓库 Secret `PERIDOT_VENDOR_ARCHIVE_URL`、`PERIDOT_DATA_SEED_URL` 在运行时下载并校验 SHA-256。归档和 Apple 输入都不进入公开仓库。
- 远程 `LICENSE` 和组件快照附带的许可证是源码再分发所必需的文件，不属于发布的二进制素材。

## 合并后的验证

先在配套的 `UniXNU/` 根目录核对分支、组件和补丁，再准备构建树。`fetch` 需要网络并可能更新设备仓库的 `unixnu.lock`。

```sh
git rev-parse HEAD
git -C ../UniXNU-sm8635-common rev-parse HEAD
git -C ../UniXNU-peridot rev-parse HEAD
./unixnu defconfig peridot_defconfig -D ../UniXNU-peridot
./unixnu status --json -D ../UniXNU-peridot
python3 scripts/porting-record.py check --device ../UniXNU-peridot
./unixnu fetch -D ../UniXNU-peridot
./unixnu tree -D ../UniXNU-peridot
```

`profiles.os` 应指向设备仓库中的 `os-profiles/ios-27.0.1-24A446-v57ap`。从核心目录切换至设备仓库，先预览参数，再检查依赖和补丁序列。`--check` 可能下载源码和 IPSW 成员。

```sh
cd ../UniXNU-peridot
scripts/package.sh --dry-run --os ios-27.0.1-24A446-v57ap --page-size 16k --gpu-backend native --uefi ../Mu-Silicium
scripts/package.sh --check --os ios-27.0.1-24A446-v57ap
```

完整打包还需要配套工具链、同级 `Mu-Silicium`、厂商固件、对应 IPSW 和 Data 种子等本地输入。`[payload.adt] unique_chip_id = "required"` 要求提供平台种子。以下示例在设备仓库中执行，`UNIXNU_UNIQUE_CHIP_ID` 和 `DATA_SEED` 分别为本机设置的平台种子和原始 Data 种子文件路径。

```sh
scripts/package.sh --os ios-27.0.1-24A446-v57ap --page-size 16k \
  --gpu-backend native --uefi ../Mu-Silicium \
  --unique-chip-id "${UNIXNU_UNIQUE_CHIP_ID:?}" --data-ramdisk "${DATA_SEED:?}"
```

`--dry-run` 只解析参数，`--check` 在编译前结束。设备的 NativeMetal V2 测试使用另行打包的 addon，不能从 `--gpu-backend native` 推断镜像已包含该插件。真机结果以 [porting.toml](../porting.toml) 中对应镜像的记录为准。
