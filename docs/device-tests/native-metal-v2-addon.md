# peridot NativeMetal V2 GPU addon 构建与验证

> 本文保留当时的 D17AP 构建输入和分轮记录。下列 `d3eaca6` 是测试使用的 NativeMetal 版本，`build-native-metal-ios27.py` 来自文中指定的 Uke 工具树。设备仓库提供的是 `scripts/pack-native-metal-addon.py`。V57AP 的实际测试范围见 [porting.toml](../../porting.toml) 的 `packaging` 记录。

本文记录 peridot（SM8635 / Adreno 735 `0x43030b00`）进入 Metal/WindowServer
阶段的 GPU addon 构建路径。只允许 `fastboot boot` 临时验证，禁止 `fastboot flash`；
不改 `super`、`userdata`、`vbmeta`，不持久化测试镜像。

## 固定输入

| 项目 | 值 |
| --- | --- |
| NativeMetal | `Allenwdk/NativeMetal` `feat/a735-bringup` `d3eaca6c8faf0c87b8176e7aae148ea77a66ee7d` |
| Mesa | commit `85fda3b36405bcaea8bffc64aa4f2651dc90770d`，tree `b72ff1eb2138026ed6aba524770899faabf7d7c8` |
| 目标 | `arm64e-apple-ios27.0`，chip `0x43030b00` |
| Rust | `1.98.0` + `rust-src` |
| SDK | Kxbuild `iPhoneOS27.2.sdk`（header 与 link 可共用；链接需补 `IOGPU.framework` 最小 `.tbd`） |
| 签名 | Procursus `ldid` Linux x86_64，4 KiB adhoc，`CodeDirectory v=20400` |
| 输出 bundle | `NativeAdrenoMetalV2.bundle`，principal class `NativeAdrenoMetalV2Device` |
| 输出 worker | `NativeAdrenoShaderCacheWorker` |

当前构建产物：

- 插件 CDHash：`41d29180e23829e05e9e51d7cff8ff174278cb6a`
- worker CDHash：`a4a243706d7deff80bad4db2fbdb047143c20000`
- `gpuaddon.bin`：6 个条目，2,643,032 字节，SHA-256
  `6069692a27a340b5b80e765e7e4a6367793497934b2956076b7130c9b2f1ba4d`
- `owner-trust.bundle`：3 个模块（两份 D17AP 官方模块字节不变 + 1 个 owner
  模块），SHA-256 `05ab3870b8f2f2d5270cdcc3294f08a284608038ea36dc3e205abc1436390889`

## Linux 构建 NativeMetal

在 WSL 中准备固定 Mesa 与 NativeMetal 源码：

```bash
git clone --depth 1 --branch feat/a735-bringup \
  https://github.com/Allenwdk/NativeMetal.git ~/refs/native-metal-a735

mkdir -p ~/refs/mesa-work && cd ~/refs/mesa-work
git init -q
git remote add origin https://gitlab.freedesktop.org/mesa/mesa.git
git fetch --depth 1 origin 85fda3b36405bcaea8bffc64aa4f2651dc90770d
git checkout -q FETCH_HEAD
```

使用 Uke `uke-clean-20261202` 分支的 `scripts/build-native-metal-ios27.py`。脚本
默认从核心树 `.cache/mesa-venv` 调用 Meson/Ninja；在 WSL 准备 venv 安装
`meson ninja mako pyyaml packaging`，并安装 `bison flex glslang`（conda-forge
可用）。运行示例：

```bash
cd ~/refs/unixnu-uke-clean
env PATH=/home/sypw/kxbuild/bin:/home/sypw/.cargo/bin:/home/sypw/.cache/peridot27/mesa-venv/bin:/home/sypw/miniconda3/bin:/home/sypw/kxbuild/Developer/Toolchains/6.4.2/usr/bin:/home/sypw/swift/usr/bin:/usr/bin:/bin \
  python3 scripts/build-native-metal-ios27.py \
  --header-sdk /home/sypw/kxbuild/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk \
  --link-sdk /home/sypw/kxbuild/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS.sdk \
  --source /home/sypw/refs/native-metal-a735 \
  --mesa-git /home/sypw/refs/mesa-work --jobs 8
```

链接期注意事项：

1. Kxbuild SDK 的 `PrivateFrameworks` 缺少 `IOGPU.framework` 的 stub。可放入一个
   仅导出 `_OBJC_CLASS_$_IOGPUMetalDevice` 与
   `_OBJC_METACLASS_$_IOGPUMetalDevice` 的 `IOGPU.tbd`；运行时仍解析系统卷上的
   `IOGPU.framework`。
2. Kxbuild `codesign` 需要有效许可证；无许可证时使用 Procursus `ldid` Linux
   二进制。脚本原本调用 `codesign` 的两处可由 `ldid -Cadhoc -Hsha256 -M -S`
   替代，随后用 `ldid -h` 检查 `CDHash`、`v=20400` 与 `flags=0x2(adhoc)`。
3. bundle 签名先递归签目录生成 `_CodeSignature/CodeResources`，再直接重签主
   可执行文件补上 `CS_ADHOC`；`CodeResources` 不包含主可执行文件。

## 打包 addon 与 owner trust

仓库脚本负责校验、打包和生成 owner trust：

```bash
python3 scripts/pack-native-metal-addon.py \
  --bundle ~/refs/unixnu-uke-clean/build/native-metal-ios27/NativeAdrenoMetalV2.bundle \
  --worker ~/refs/unixnu-uke-clean/build/native-metal-ios27/NativeAdrenoShaderCacheWorker \
  --ldid ~/.local/bin/ldid \
  --output-dir out/native-metal-build \
  --ipsw-dir out/ipsw/24A446 \
  --status out/artifacts/driver-fileset/status.json
```

脚本会：

- 读取 bundle 的 `Info.plist`，要求 `CFBundleExecutable=NativeAdrenoMetalV2`、
  `NSPrincipalClass=NativeAdrenoMetalV2Device`；
- 打包 `addons/NativeAdrenoMetalV2.bundle/*`、
  `addons/NativeAdrenoMetalV2.publish` 与可选的 AIR worker；
- 读取并校验两份 D17AP trustcache，保留其版本 2 模块原始字节，追加一个排序、
  去重的 owner 模块；
- 回读 NGPUADD2，写出 `report.json`。

## 构建 peridot 临时镜像

`scripts/build-peridot-entry.py` 的 `--gpu-addon` 必须同时搭配
`--owner-trust-cache`。当前 helper 的实际调用参数为：

```bash
python3 pack/build-peridot-entry.py \
  --fileset --allow-unqualified-fileset --timer --ipsw-trust \
  --gpu-addon "$repo/out/native-metal-build/gpuaddon.bin" \
  --owner-trust-cache "$repo/out/native-metal-build/owner-trust.bundle" \
  --cpu-init 3 --checkpoint unmappedPanic \
  --progress-grid --lock-grid --ufs-root \
  --sheng-log --sheng-diag --sheng-autoreset 300 \
  --watchdog-idle 420 --watchdog-max 600 --watchdog-grace 8 \
  --data-ramdisk "$cache/helpers/aligned-pack/old-EFI__UniXNU__Payloads__scratch-data.img" \
  --artifact-label metal-wd420
```

`build-peridot-entry.py` 在带 GPU addon 时把 payload 从 92 MiB 增至 96 MiB，并
记录 `gpu_addon_sha256`、`gpu_addon_entries`、`owner_trust_cache_sha256`、
`owner_trust_modules`。镜像构建后用
`peridot-timed-test.py --archive-only` 校验 metadata 和 image SHA。

## 设备验证与判读

1. 只通过 `scripts/peridot_fastboot.py` 认领的 live-session 探针执行临时
   `fastboot boot`；不要用 SDK fastboot 客户端回退。
2. 启动后优先检查持久 BootLog 的归属，再看：
   - `A files=`：应大于 0；`A files=-1` 说明 addon 未到达 `/private/var/ngpu`。
   - `UKE GPU ADDON`、`M`/`K` 行：确认 addon 挂载和 Metal 发布阶段。
   - `NativeAdrenoMetalV2.bundle`、`NSPrincipalClass`、CDHash 与 AMFI 日志：
     确认插件被发现和加载。
   - `backboardd` 栈：是否还停在 `CAWindowServer` → `AccelServer::renderer` →
     `CAMetalContextCreate`；以及 `[display state]`、`prepare calls` 是否从全零
     开始变化。
3. 若插件加载后仍无 SpringBoard UI，再转回 WindowServer/显示扫描链；不要仅凭
   `M s5` 或 addon 挂载成功声称桌面可用。

## 2026-12-25 临时启动结果

本轮 boot 的镜像为
`out/artifacts/driver-fileset/unmappedPanic-3s-timer-wd420-600-8-trust-ufs-root-data-gpu-metal-wd420/peridot-xnu-entry-ram-only.img`，
102,928,384 字节，SHA-256
`2bc84085d948cf7edc938b9cf7508497ed797dffb95190d3a070d9b87bcfefcb`；kernel
`source_sha256` 为
`1cbef52c0ef407429234a80d3daa5fc76860b81c73fb03e2045320bab187d23d`。采集目录为
`out/captures/20261225-010704-2bc84085d9/`，通过 fresh `OKAYperidot` 探针和临时
`fastboot boot` 进入，未写入任何分区。

- 持久 BootLog 归属通过；`A files=6 wr=6 same=0 fail=0 err=0 mount=5/0` 证明
  NativeMetal V2 addon 已挂载 6 个文件。
- GPU 探针已实际运行：`X4 GPU m9 gcc=ok cc=ok sm=ok gp=skip io=0 pw11`。这确认
  `native_legacy_display_late_probe()` 的弱调用和
  `_sheng_gpu_power_probe` 构建门禁生效。
- 探针随后停在 `X5 GMUCTX step 1 running`。该 step 对应
  `NativeAdrenoGmuContext::Allocate`：`NativeAdrenoGmuAllocator::allocate()` 以
  物理连续方式申请 `0xffc000` 字节 icache，在碎片化内存上阻塞，尚未进入
  `gmuPrerequisites()`、`ShengGmuColdStart()`、`publishMetal()` 或
  `IOAcceleratorES` 发布。
- `[display state]` 仍全零，`prepare calls=0`；`backboardd` 四次因
  `EXC_ARM_DA_ALIGN` 退出（169.188s pid 65、212.881s pid 148、268.995s pid 172、
  303.074s pid 201），屏幕仍是 UniXNU 背景和 caller grid，没有 SpringBoard UI。

下一步是去掉 GMU payload 的物理连续性要求，改为分散页并由 GMU SMMU 映射，同时
把 descriptor 映射成 write-combined 的内核 CPU 视图。只有 `IOAcceleratorES`
发布、`CAMetalContextCreate` 不再失败、`prepare calls` 增长或出现 SpringBoard
UI，才视为显示栈推进。

## 2026-12-25 GMU context 分配修复结果

镜像 `f4adf215f644660e8ba2e6a5af0bfe1ff9056460ad761dbdc39b096e7c95ccd2`
（source `20b45a9048dcd40fde62fedcdb6f62f32c408a4f32ff95417eba0a7eb771c83f`）
在 capture `out/captures/20261225-013800-f4adf215f6/` 中临时启动，持久 BootLog
归属通过。GMU payload 改为分散页后，`GMUCTX step 1` 不再阻塞：

- `X4 GPU m9 io=0 pw11 G1/0/0/0`
- `X5 C s7 f0 l3 u2/1 pe0000005 o1 h505 g303`
- `X6 pe0000005 o1 l44440016 g0303 h505 b111013 v3`
- `X7 S skip c7/0 p0 s1 i1`

`C s7 f0` 表明时钟序列完成，`G1/0/0/0` 是 GMU reset/retention/RSC/HFI 状态。
`S skip ... p0 s1 i1` 表明命令数据库解析成功，但
`ShengGmuBuildStartup()` 返回 `AdrenoHfiStartupInvalid`，冷启动未开始。当前
`scripts/data/peridot-gpu-inputs.json` 的 `gpu_opps` 按频率降序，而 HFI 启动
配置要求升序；这是下一处修复点。`[display state]` 仍全零、`prepare calls=0`，
`backboardd` 仍在 `EXC_ARM_DA_ALIGN` 崩溃，未出现 SpringBoard UI。

## 2026-12-25 OPP 升序与 arm64e 强固件结果

镜像 `3acbe52519ed700ea1f2170c56b63636229e0f70de4e0412fe51ead36abc4352`
（source `49ae8fd3df8020c9f5c16d6860cb35c8e3d115cb149141c4ca68917ebaab3160`）
在 capture `out/captures/20261225-021852-3acbe52519/` 中临时启动，持久 BootLog
归属通过。

本轮修正两处输入问题：

- 将 `scripts/data/peridot-gpu-inputs.json` 的 `gpu_opps` 改为 HFI 要求的频率、
  level 升序，并在 `scripts/prepare-peridot-gmu.py` 加入拒绝非升序表的检查。
- `scripts/build-adreno740-kits.py` 改为按内核实际目标编译 `firmware.o`。此前
  对象固定为 `arm64-apple-ios17.0`，导致 arm64e 内核链接到弱空固件。新对象由
  `llvm-nm` 确认 `_native_adreno_firmware_image` 为 arm64e 切片中的强外部符号。

真机持久日志首次出现短暂的 `X7 S running`，说明
`ShengGmuLoadAndStartHfi()` 已实际执行。最终状态为：

- `X4 GPU m7 G1/0/0/0>G1/1/0/0`
- `X6 P1 g0 k0 e0 t0 n0 0ms s0 h0 r0`
- `X7 S6 ph5 h1 f0 H0 r00 a0 c0 v1`

`S6` 是 `ShengGmuTimeout`，`ph5` 对应释放 CM3 复位后等待
`REG_GMU_CM3_FW_INIT_RESULT`；`h1` 证明完整固件哈希已验证，`v1` 证明起始
reset/retention/RSC/HFI 状态检查通过。`f0`、`H0` 和 `r00` 表示固件仍未写入
初始化结果，HFI 也未就绪。探针随后重置并保留资源，没有到达 `publishMetal()`、
`IOAcceleratorES`、`prepare calls` 或 SpringBoard UI。

下一步是核对 CM3 启动所需的寄存器写入、TCM/icache 映射和启动地址配置，定位
固件为何在释放复位后没有产生 `FW_INIT_RESULT`。

## 2026-12-25 A735 RSC/PDC 修正结果与缓存实验回退

对照同代 Adreno 735 的成功启动记录后，发现
`scripts/data/peridot-gpu-inputs.json` 的 RSC/PDC 序列误用了 A740 分支：
`HIDDEN_TCS_CMD0_DATA+4` 写成了 `0x80000021`，sequencer memory 写在了
`0x550..0x560`。A735 应使用 `0x80000000` 和 `0x600..0x610`。
`scripts/prepare-peridot-gmu.py` 现在从非 A740 分支生成这两处，并新增
`validate_recorded_rsc()` 拒绝旧序列；`tests/peridot/test_gmu_votes.py`
覆盖正确序列和 A740 拒绝路径。

镜像 `0b8a12551d5bd2c7932ca8b126b12c3113cd7b597de7a3fe26abc409ce381cbc`
（source `d8cc1aa2fb1e01d1e1b754e1d96e95cc15c2921b118a467c3e3def86ca9dedd6`）
在 capture `out/captures/20261225-025841-0b8a12551d/` 中临时启动，持久 BootLog
归属通过。生成头已使用 A735 序列，但结果不变：

- `X4 GPU m7 G1/0/0/0>G1/1/0/0`
- `X6 P1 g0 k0 e0 t0 n0 0ms s0 h0 r0`
- `X7 S6 ph5 h1 f0 H0 r00 a0 c0 v1`

因此 RSC/PDC 分支不是 phase 5 的唯一原因。当前更可疑的是分散页 GMU payload
的 CPU 写入没有到达 GMU 通过 SMMU 读取的位置：这些页通过
`kIOMapWriteCombineCache` 映射，但 XNU 的映射选项不一定改变页本身的 cache
属性，写入可能仍留在 CPU cache 中，`dsb sy` 只排空写缓冲而不回写脏行。

此前镜像 `cc7af0f8d8f892344a65539ad5bc801af3902c8d1aaffd50baa7f52281c80098`
在 capture `out/captures/20261225-024058-cc7af0f8d8/` 中尝试在每次 barrier 里按
首物理地址清理整块 16 MiB。该做法对分散页会扫描错误的大段物理内存，并在多个
barrier 上重复执行，最终停在 `X7 S running`，持久日志只到 10 秒，约 420 秒后
被 idle watchdog 回收；该改动已撤回。后续应按 `NativeAdrenoMemory::spans()`
的真实物理 span 清理，而不是按首地址和总长度清理。

本轮仍无 `publishMetal()`、`IOAcceleratorES`、`prepare calls` 或 SpringBoard UI。

## 2026-12-25 poll 子阶段定位到 wait：改为局部有界自旋

镜像 `9df485dd5cc17057b812cb2a29d454bb815de8e3623ffddfa0485ac9b0cd3d80`
（source `f37162235514419f86d869bc07ef81b1b7f0e4b6492c2532c5f4bb787677b2da`）
在 capture `out/captures/20261225-042714-9df485dd5c/` 中临时启动，持久 BootLog
归属通过。`X7` 显示 `S poll 6`：fault 读取、`FW_INIT_RESULT` 读取和 barrier 均
已返回，阻塞位于进入 100 µs wait 之后；设备仍由 idle watchdog 回收。

`coldWait()` 的 `IODelay(100)` 在无 CPU idle latency 的单核启动环境中会按定时
器睡眠，短间隔可能被放大到远超轮询预算。现在改用 `mach_absolute_time` 的局部
有界自旋，不改变系统级 CPU idle 策略。下一镜像可区分固件 `FW_INIT_RESULT`
仍未就绪、poll 真正超时和失败后的 `reset_after_failure()` 路径。

## 2026-12-25 bank 2 仍卡 phase 5：细分 poll/reset 子阶段

镜像 `451813029e6c0f0d8b3690c571bbd2415f5fc6b723d8c5211d8ba8ec50b4eeb2`
（source `3d8d70c3a65125d1eb4c9b98aebc935d60020b21a356fa3c8e548f7c2f46b3fd`）
在 capture `out/captures/20261225-041236-451813029e/` 中临时启动，持久 BootLog
归属通过。使用 bank 2 / ASID 3 后 `X7` 仍为 `S phase 5`，设备约 461 秒后由
idle watchdog 返回 bootloader；bank 选择不是 phase 5 的阻塞原因。

为区分 phase 5 的 `poll()` 与失败后的 `reset_after_failure()`，新增子阶段：
poll 1=进入 fault 检查、2=fault 检查返回、3=`FW_INIT_RESULT` 读取返回、
4=进入 barrier、5=barrier 返回、6=进入 wait、7=wait 返回；reset 1..4 分别覆盖
`SYSRESET=1` 写入前后、barrier 后和回读后。下一镜像的 `X7` 将显示
`S poll N` 或 `S reset N`。

## 2026-12-25 write-combined 后仍卡住：增加 phase 回调

镜像 `d6e95ccc1d2ac9cd50dbe77421ab5b8d47e253a1c811145566254bc47ea231da`
（source `0e16a683d3b6577af1a61446abbb057278697dcfdd088024a48b26b9f5addefe`）
在 capture `out/captures/20261225-034310-d6e95ccc1d/` 中临时启动，持久 BootLog
归属通过。`[maint]` 为 `alloc 10/32888`，`[wc]` 为
`passes=47 ms=1 MiB=32`：五个 payload 的 write-combined 分配维护已执行，后续
barrier 不再做 16 MiB flush，但设备仍停在 `X7 S running`，持久日志只到 10 秒，
约 460 秒后由 idle watchdog 返回 bootloader。

因此卡点不在 cache flush，也不能仅凭 `X7 S running` 判断是 phase 5。已给
`ShengGmuConfig` 增加可选 `progress(cookie, phase)` 回调：load 阶段报告 1..7，
load 返回报告 `0x80|status`，HFI 启动返回报告 `0x100|protocol_status`。
`GpuPowerProbe` 把它显示在 `X7` 行，下一镜像可区分 `FW_INIT`、HFI ready 和
返回后的 `readGmuState()`/`gpuOn()` 路径。

## 2026-12-25 phase 回调定位到 phase 5，切换到 GMU bank 2

镜像 `b95965e8c8e2f1180a26cd551cdab1127a8e8739dda1e3c81dcfc279ba5cd691`
（source `f0bb560b598c4dd8ab281b8a13efcd39b56c59093350f3fa074d32a289a9b4c3`）
在 capture `out/captures/20261225-035803-b95965e8c8/` 中临时启动，持久 BootLog
归属通过。`X7` 明确显示 `S phase 5`，`[maint]` 为 `alloc 10/32888`，`[wc]`
为 `passes=47 ms=1 MiB=32`；设备没有从 phase 5 返回，约 460 秒后由 idle
watchdog 返回 bootloader。

phase 5 已排除 HFI 和 `gpuOn()`，但还可能是 `FW_INIT_RESULT` 轮询或其失败后的
`reset_after_failure()`。当前 GMU context 使用 bank 1 / ASID 1；同代成功案例使用
bank 2 / ASID 3。将 `kGmuBank` 改为 2、`kGmuAsid` 改为 3，保持 stream 5 和
SMR slot 2，验证是否解除 phase 5 的挂起。

## 2026-12-25 按 span 清理实验失败，改用页级 write-combined

镜像 `a7c841d453d780248f721a380c2e246d2350d65018ae6a7fbff1648f0db156a6`
（source `9518988df017d901e9f15e3c382434bf9bab826e0d66e0083a4a4538287eaba8`）
在 capture `out/captures/20261225-032633-a7c841d453/` 中临时启动，持久 BootLog
归属通过。该镜像在 `coldBarrier()` 中按真实物理 span 对五个 GMU payload 做
clean/invalidate。`[wc] maintenance passes=77 ms=6 MiB=128` 证明维护实际执行，
但设备仍停在 `X7 S running`，持久日志只到 10 秒，约 460 秒后由 idle watchdog
返回 bootloader。因此对已经通过 write-combined 视图使用的 GMU 页反复做物理
cache 维护不是正确路径，该实现已撤回。

改为在 `NativeAdrenoGmuAllocator::allocate()` 分配每个 payload 后调用
`NativeAdrenoMemory::makeWriteCombined()`：由 pmap 把页本身的属性设为
write-combined，并清理/失效分配时的零页，而不是只依赖调用方的
`kIOMapWriteCombineCache` 映射选项。这样 CPU 写入直接到 DRAM，GMU 通过
non-cacheable SMMU 映射读取，后续 barrier 不再需要 16 MiB 级别的 cache 维护。
本轮仍无 `publishMetal()`、`IOAcceleratorES`、`prepare calls` 或 SpringBoard UI。

## 2026-12-25 GMU 冷启动成功：推进到 `gpuOn()` HFI wait

镜像 `f9eec6e06c8c7221dcb492e224f3664cf5431f1827d4f1e10a5cdb69072170c0`
（source `3271b727b5acd6a39934422c2ef653a647a62e520df9d9803f66d69706842a07`）
在 capture `out/captures/20261225-044333-f9eec6e06c/` 中临时启动，持久 BootLog
归属通过。`X7` 为 `S0 ph7 h1 f100 H1 r11 a0 c1 v0`，`X6` 为
`P0 g8 kc6 e0 t0 n4 0ms`，确认 GMU 冷启动及启动 HFI 交换成功；设备仍由 idle
watchdog 回收。

`gpuOn()` 的首次频率投票仍通过 `hfiWait` 使用 `IODelay(100)`。现将该路径及
OOB ack、preemption 重试、ring fallback 的短等待统一改为 `coldWait` 有界自旋，
并在 `X7` 报告 `S gpuOn vote/oob/start`，以继续定位 GPU 启动停点。

## 2026-12-25 `gpuOn()` 成功：GPU context 改为分散页分配

镜像 `3e67ef0fd3bb4c418c787b1c42cfe83f59a4374dc789768ccb52b19858b427bb`
（source `df82614536148108be8eda2e50bb276174ee03d2b9abe6528312f43e725a3351`）
在 capture `out/captures/20261225-045757-3e67ef0fd3/` 中临时启动，持久 BootLog
归属通过。`X5` 显示 `X v0/0 o3 x3>0 cf8222800 R00000001 H8 P1/1`，`X7` 到达
`S gpuOn start`；随后 `X6` 停在 `Q step 1 running`，即 GPU context 的 buffer
分配阶段。

`NativeAdrenoGpuContext::bringUp()` 仍为 11 个 buffer 请求物理连续页，其中
Adreno735 的 preemption record 为 0x225000 字节。现改为分散页分配，并通过
`NativeAdrenoGpuBuffer::descriptor` 在 `GpuPowerProbe` 中映射完整 CPU 视图；
分配循环增加 `0x100+i` 进度码，便于继续定位。

## 2026-12-25 GPU context Ready：CP init 未取 ring

镜像 `f106dc0eddd1ea38d216f1efc9731e2821790dfbd43f44223ea1d8ce7b3081cb`
（source `a1a1b95a25be5315f8b1904c74a089e1e73541aca325038743588995585695e3`）
在 capture `out/captures/20261225-051357-f106dc0edd/` 中临时启动，持久 BootLog
归属通过。`Q s7 st0 k0/0 p5e1 r4v1 n82` 表明 GPU context Ready；
`X7 C6sent R800005 I200 F0 r0/11 m0/0 s400` 表明 CP init 已提交但 CP 未取 ring。
同轮 `backboardd`、`SpringBoard` 已启动并留有进程栈，但无 Metal 服务。

用 `sheng-gpu-llcc=0` 的 capture `20261225-052825-e74938cdbf/` 复测仍为
`R800005`、`r0/11`，因此已撤回该 boot arg。下一镜像在 CP wait 超时时记录
`CP_INTERRUPT_STATUS`、`CP_PROTECT_STATUS`、`CP_STATUS_1` 及 CP RB/SQE
寄存器读回，继续定位 CP 取指失败原因。

## 2026-12-25 CP illegal instruction：GPU context 改用 write-combined

镜像 `dc97a1eb5c8b58ecb203f4a4f7929d9425c83a4660a639374c58de086db948e2`
（source `4aeebc0b747add881513af45f42bfdf4819e05d5b64d0fd46ef00194efe30ee6`）
在 capture `out/captures/20261225-054538-dc97a1eb5c/` 中临时启动。`msgbuf` 中
`UKE GPU CP wait status=1 seen=0 R=800005 I=200 F=0 CI=80 CP=0 S1=80000006
RB=200000 RC=20c SB=100000 SC=1`：`CI=0x80` 为 `CP_ILLEGAL_INSTR_ERROR`，
而 RB/SQE 基址与使能读回正确。

GPU context buffer 之前仍为默认 cacheable，ring/SQE 发布只有 `DSB`；现改为
`makeWriteCombined()`，与 Normal non-cacheable 的 SMMU 映射一致，并补充
`CP_SQE_STAT` PC/header 诊断。

## 2026-12-25 GPU context write-combined 实验阻塞启动

镜像 `d2dc917a5eada83df43c61df44c382b75cb4b29f32ebd72c038f7ade9fe21ab4`
（source `f3ec3555bb04a6b53e3c4fdbbf6b24b39abcadfb5de402fe8df53f3d1a3f817d`）
在 capture `out/captures/20261225-060421-d2dc917a5e/` 中临时启动后，`msgbuf`
停在 28.28 秒的 launchd shared region，没有 `UKE GPU LLCC`，`X0..X7` 全空，
460 秒后由空闲看门狗返回 bootloader。同镜像复跑
`out/captures/20261225-061341-d2dc917a5e/` 结果相同。

因此撤回全部 GPU context buffer 的 `makeWriteCombined()`，恢复
`declareSynchronized()`；保留 `CP_SQE_STAT` 超时诊断，下一轮只针对 CP 读取的
SQE/ring/memptrs 做局部可见性处理。

## 2026-12-25 恢复启动并读取 CP SQE 状态

镜像 `4cc2d4f1c70622ed9f41b50e3853c8c9082c2e3b6f9e7bf1173bfd448b34e931`
（source `2652f6e29413aed267a491ee342fef86eab43af501c683392b1e7e1d451035ef`）
在 capture `out/captures/20261225-062848-4cc2d4f1c7/` 中运行 220 秒，持久日志
归属通过。`backboardd` 与 `SpringBoard` 实际启动并留有进程栈，但 CP 仍为
`R800005 I200 CI=80`，无 Metal 服务。

超时新增 `PC=0 HDR=0`；此前两次读取都没有改写 `CP_SQE_STAT_ADDR`，所以
`HDR` 不是有效 header。下一轮改为 `ADDR=0` 读 PC、`ADDR=1` 读 header，并对
CPU 写入的 SQE/ring/memptrs/power-up 物理页做局部 clean/invalidate，CPU 读
fence 前做 invalidate，不改页属性。

## 2026-12-25 CP 取指与首条命令成功

镜像 `a3bc50d724b6bbf07722fce1da632bbe8d01151aa166e5bf9fa1db620cf415ed`
（source `fecbd8fd8cd397a6a623d154ebcef4fde70994ba88e518972e2fa0ea4f4c9702`）
在 capture `out/captures/20261225-064721-a3bc50d724/` 中运行 202 秒。
`X4 H2 R1 I100000 F0 r1c/1c` 与 `[ring] fence=1/fence=2` 表明 CP 已取指并
完成 CP init 和 `CP_MEM_WRITE`，illegal instruction 消失。

探针停在 scratch 判定：GPU 写入后 CPU 直接读缓存别名，未先 invalidate，
仍看到旧值 0。现于 fence 完成后对 scratch 物理页执行 invalidate，再读取
`0x5e9a740`。

## 2026-12-25 scratch 提交前仍有 CPU 脏行

镜像 `7accd9527afaa0f14770dbce2ba0672e79af2be5e5764904c9b1ad7bc6804145`
（source `72800460167c5ec7371e05007b978c125af967d8539d1879736644a19c0f93f8`）
在 capture `out/captures/20261225-070611-7accd9527a/` 中运行 250 秒，
`X4` 仍为 `r1c/1c`，scratch 判定仍未通过。提交前 `scratch[0]=0` 会留下
CPU 脏行，读前 invalidate 可能把它回写并覆盖 GPU 结果。

现删除该预写，提交前对 scratch 做 clean-invalidate，fence 后再 invalidate
读取。

## 2026-12-25 提交前 scratch clean-invalidate 阻塞

镜像 `6292284f27ffa7480d7376223f23fc61a123ea348d2483f0777932511062b26b`
（source `fd871a19351b1aa803289882c69d792b4262d811027d1ac34ce580e30be5fb9c`）
在 capture `out/captures/20261225-072324-6292284f27/` 中只记录到
`UKE GPU ADDON`，463 秒后返回 bootloader；同镜像复跑
`out/captures/20261225-073213-6292284f27/` 结果相同。提交前 scratch
clean-invalidate 被撤回，CPU 不再触碰 scratch，只依赖分配时的
clean-invalidate 和 fence 后的 invalidate。

## 2026-12-25 CP 与 scratch 全部成功

镜像 `021676b7cae2a529a413e04185dd0cd8cafb4b9abf8d1dc34519fde9b7db330`
（source `03e363a82f483c2abad92848693944fae03c85630f08cde76677fde831180300`）
在 capture `out/captures/20261225-074631-021676b7ca/` 中记录
`C6sent` 与 `C10ok R1 I100000 F0 r1c/1c`，证明 CP init、`CP_MEM_WRITE` 和
scratch 值均成功。此后无日志并最终返回 bootloader，阻塞转入
`zapAndSecure()`；下一镜像把 `zapRow` 阶段写入 `msgbuf`。

## 2026-12-25 zap 完整成功

镜像 `561f8c7523e85bd5a251933b049fe1ab663ee100643a61817dab60b71310a4da`
（source `e89bcea6c4db13d61aec0e370854a325c32b0079e4b77f966bf0b0838dbca468`）
在 capture `out/captures/20261225-080059-561f8c7523/` 中记录 `Z1..Z7` 与
`Z9/4`，zap 完整成功。随后阻塞在 `irqAndTimer()`：其诊断性 `CP_MEMCPY`
再次写 scratch。该诊断现默认关闭并加 IRQ attach/NOP fence 阶段日志。

## 2026-12-25 IRQ attach 成功

镜像 `53fe8083ee5820f9f81e6be5f45b7fa04f0f3a3279f6f3e24cacbb60b84b87a9`
（source `88b8cc43ae5ea15e5edc04ccb5a34fb4c2e19e8c74b428d58f9ce19c669c6f06`）
在 capture `out/captures/20261225-081613-53fe8083ee/` 中记录
`I2 attach=0 readback=a003 router=0`，但没有 `I3`。SPI 已启用，阻塞发生在
20 ms 等待或首个 NOP fence；现于 attach 前清除 pending 中断并增加等待后日志。

## 2026-12-25 清除 pending 后使能 IRQ 仍阻塞

镜像 `0cbedcee24cdf874290a90c8b0d0839400509ebfe02eb8818ca66519f1e00ac1`
（source `932d531cf14c889586b0970d07ed4e13f46dbac8245c23252b876a7c72ea7705`）
在 capture `out/captures/20261225-083042-0cbedcee24/` 中记录
`preclear=100000 now=0`、`attach=0 readback=a003`，仍无 `I2a`。现默认关闭
GPU SPI attach（`sheng-gpu-irq=1` 可启用），依靠现有定时轮询继续推进 Metal。

## 2026-12-25 轮询 NOP fence 成功

镜像 `7844d09e6226e86d4fe67e1f0e6b10fe3dd99b00ad5f9929fdd3a5fb7c13c34c`
（source `da4401f3f6272a4c623237b075a6f72ac208b4836bb3400ae44b4cba0daba21d`）
在 capture `out/captures/20261225-084530-7844d09e62/` 中记录 `I2 disabled` 与
`I3 fence=1 count=0/0`，轮询 NOP fence 成功。随后阻塞在
`publishAndWrapperTest()` 前半段；已加入 attach/preemption/coherence/timer/
aperture/publish 阶段日志。

## 2026-12-25 I3 后仍停在 irqAndTimer 尾部

镜像 `7615abf1a58f09931528467dd3ac39e021342b07dbe7def944524affafd330c2`
（source `b0ea643bbcbbab31d95269f9b4f73f235b1a5c6edd0dfecabf274e7d684ada14`）
在 capture `out/captures/20261225-090034-7615abf1a5/` 中记录 `I3 fence=1`
后没有 `P0`。原因是 `I3` 后还有第二个 `IOSleep(20)`；该诊断等待已删除并加
`I4 done` 日志。

## 2026-12-25 删除等待后 Z7 阶段出现可复现回归

镜像 `5037c46aa6a05e4145a0dbe731d7c1f04cf52a35f6ec176f95cc422bea35e5b0`
（source `7f2a446afc394856661af9bb0eb2b90116d3f7e43e2925b21da4cd1af5b0fad1`）
在 capture `out/captures/20261225-091552-5037c46aa6/` 与复跑
`out/captures/20261225-092445-5037c46aa6/` 中都只到 `Z7/4`，没有 `Z9`。
现恢复 `IOSleep(20)` 但仅在 `sheng-gpu-irq=1` 时执行，避免轮询路径等待。

## 2026-12-25 Z7 成功后卡在两秒诊断等待

镜像 `fe265f6e318aedcf69f04763bcd5b198fcd90baf1bbcda6bdcacab3d6d387f26`
（source `6a95749f0d748c88b0ad303b4315ec2575aff3fa47491e966b518ba1a4ec9893`）
在 capture `out/captures/20261225-094011-fe265f6e31/` 中记录
`Z7/4 ... s0`，没有 `Z9`。`s0` 表示 CP secure-mode fence 已成功；`Z9`
位于 `zapEnd()` 的 `IOSleep(2000)` 后，阻塞点是仅用于空闲页统计的诊断睡眠。
现移除该等待并继续验证 `Z9 → I4 → P0`。

## 2026-12-25 删除 zap 睡眠导致启动布局回归

镜像 `943460ebe5e5d5bf0119db41802b1d86e1939b45f8c6ee12f9f9d52d7f845570`
（source `741df4cd1b38ad4d71bf3a8bf9a2ba2c2cd0899d4a5cf37da2647e9ceadef940`）
在 capture `out/captures/20261225-095543-943460ebe5/` 和复跑
`out/captures/20261225-100434-943460ebe5/` 中均只到 launchd shared-region，
没有 `UKE GPU LLCC` 且 `X0..X7` 全空。删除 `IOSleep(2000)` 后的代码布局回归
稳定复现；现改为 `IODelay(1)` 保留单参数调用形态并绕过睡眠路径。

## 2026-12-25 IODelay 仍早期停滞，布局判断被推翻

镜像 `a9902da82fa026b146dd815241dd2003d912e3542481726584e7913c3e628c31`
（source `b8a9fd7bef110bf584fa7df028365519697677b63adb91ce47012d6311fc4681`）
在 capture `out/captures/20261225-102105-a9902da82f/` 与
`out/captures/20261225-104012-a9902da82f/` 中都停在 launchd shared-region，
无 `UKE GPU LLCC`。原样复跑归档 `fe265…`（capture
`out/captures/20261225-103023-fe265f6e31/`）仍到 `Z7/4 ... s0`。两内核
只有 `zapEnd` 3 个代码字节不同，函数地址布局一致；布局回归解释被推翻。
现恢复 `IOSleep(2000)`，改用启动参数路径验证 zap 之后的阶段。

## 2026-12-25 运行期跳过 zap 以继续发布探针

恢复 `IOSleep(2000)` 后重建产物 source 精确回到
`6a95749f0d748c88b0ad303b4315ec2575aff3fa47491e966b518ba1a4ec9893`。临时在
`board.toml` 加入 `sheng-gpu-zap=0`，跳过 zap 及其尾部睡眠，直接观察
`I0/I4/P0…P7`；测试脚本同时校验该可选参数确实出现在 boot image 中。
此配置不用于声称 zap 认证完成，只用于定位发布链路。

## 2026-12-25 跳过 zap 后到达 P6

镜像 `869577bc83067a91778050e6bafeb20d6c0f35c963dcd570a6e9eb03a2f79ed3`
（source `6a95749f0d748c88b0ad303b4315ec2575aff3fa47491e966b518ba1a4ec9893`）
在 capture `out/captures/20261225-105728-869577bc83/` 中记录
`I0..I4`、`P0..P6`，没有 `Z` 行也没有 `P7`。持久槽
`[gpu preempt] ... check 0 0 0 e00002d6 ffffffff f7` 表明 CP 表切换探测的
`waitAll` 超时且 live VM 未释放。随后核对 Linux mainline
`a6xx_set_pagetable()`（正常路径是在 ring 中发送 `CP_SMMU_TABLE_UPDATE`，
memstore 的 TTBR0 写入用于调试/抢占）、UniXNU `adreno740.md` 的 mode 2
参考配置，以及已完成移植的 uke（`sheng-gpu-preempt=2`、无 `gpu-ttbr`）和
fuxi（临时 `gpu-ttbr=1` 在 ZAP 修复后移除并确认 `tableMode=2`）。因此
`gpu-ttbr=1` 只是强制 CPU 写 TTBR0 并绕过 `checkCpSwitch()` 的诊断回退，
不是 peridot 的必需配置，也不应作为最终桌面路径。已从 `board.toml` 移除；
下一步保持 mode 2，定位 peridot 的 `checkCpSwitch()` `waitAll` 超时。

## 2026-12-25 Z7→Z9 卡点与上游启动时序

恢复默认 ZAP 并提高 `probeThread` 优先级后，capture
`out/captures/20261225-135057-e0b6cd3616/` 到达 `Z7/4 ... s0` 但没有
`Z9`；把 `zapEnd()` 改成 `IODelay(1)` 的 capture
`out/captures/20261225-140738-d44649330e/` 在 461 s 返回 bootloader，
持久日志结束在 launchd shared-region，没有可归属的 `UKE GPU`、`Z9`
或 `P7` 行。高优先级不是有效修复。

已完成移植的 fuxi 在 `7bc5f55` 中把固定 10 s probe sleep 改成可选
`gpu-delay-ms`（默认 0），导出 `native_gpu_metal_stage` 与
`native_gpu_probe_done`，并在 launchd/backboardd 前等待 AGXAccelerator
发布；`b638503` 直接删除 `zapEnd()` 的 2 s 睡眠。peridot 现对齐这一
模式：恢复 `kernel_thread_start()`，删除 `zapEnd()` 的诊断等待，并在
`probeThread` 中用可选 `gpu-delay-ms`（默认 0）替换固定 10 s 睡眠，同时
导出 Metal stage 与 probe 完成状态。Capture
`out/captures/20261225-142526-9a0cff5f0d/` 在 `bsd_autoconf()` 内加入
fuxi 的 8 s 等待后没有产生新 BootLog 头，因此不保留该阻塞等待。保持
`gpu-delay-ms` 默认 0 的 capture
`out/captures/20261225-144404-3231c7da62/` 也没有新 BootLog 头，说明
立即初始化 GPU 会与 `bsd_autoconf()` 后半段竞争。现通过上游保留的
可选参数在 `board.toml` 设置 `gpu-delay-ms=1000`，让日志监视器先启动，
的 capture `out/captures/20261225-145543-a8f701f99f/` 恢复了新鲜
BootLog，但停在 `bsd_autoconf: calling kminit` 且没有 GPU 行，说明
1 s 仍太早。现使用先前实机证明安全的 `gpu-delay-ms=10000`，同时保留
删除 Z7 后 2 s 睡眠的改动，避免 GPU 线程再次让出给 launchd 的
`fcntl` 自旋。普通优先级下 capture
`out/captures/20261225-150715-5460fc3a23/` 仍无 `UKE GPU` 行，
launchd 停在 `fcntl`（优先级 37），因此探测线程改用优先级 64
（`MAXPRI_USER + 1`）：高于用户态、低于内核日志线程，避免
`MAXPRI_KERNEL=95` 饿死取证。优先级 64 的 capture
`out/captures/20261225-152741-4ab974d8fe/` 仍无 `UKE GPU` 行，故改用
`MINPRI_KERNEL`（80），既进入内核优先级又低于日志线程的
`BASEPRI_KERNEL`（81）。保持 `sheng-gpu-preempt=2`，不使用
`gpu-ttbr=1`；下一轮验证 `Z9/4`、mode 2 的 `checkCpSwitch()`、`P7`
与 Metal 发布。

## 2026-12-25 核心 4a9aab78 同步后的 Metal 诊断镜像

核心 `peridot/ios27` 已合并上游 `main` `4a9aab78c1f42c1819ad8e994da7743e4ad1e14a`
（合并提交 `a566132ec52d5c586dd4ef219c3746178a6ed4ee`）。重建的 fileset
candidate `94897c1248c9662254e141772178fb2db855e118de14d3ae77269202480b2fd5`
通过构建门禁：`mapping_complete=true`、missing 0、stubbed modules/targets/references
17/92/92，`loadable=false`、`runtime_qualified=false`。`shared-region-size.patch`
将 shared region 扩大到 8 GiB，`rootvnode-union-refcount.patch` 修复 SystemOS
union mount 的 rootvnode 引用计数，`assym.s` 中 `BOOTSTRAP_TABLE_BYTES=139264`
（34 个 4 KiB 页）避免 8 GiB 映射耗尽 bootstrap tables；`vm_shared_region.o`
与 `kern_exec.c` 的对象检查已确认对应路径存在。

`patch-xnu-entry-probe.py` 现同时识别 DEVELOPMENT 与 RELEASE 的
`proc_prepareexit` vararg ABI。RELEASE 打包安装 critical exit grid
`0xfffffff00a5d1230`，log wrapper `0xfffffff00a2ff970`，flush
`0xfffffff00a8d81a0`，并记录 `critical_exit_pid_format=true`。最终诊断镜像
`bd05edbb3dcfdb6d8c553f152273492f62f39b8dbe1bafcc7012581429c6e3f2`
（102,928,384 字节）通过 `peridot-timed-test.py --archive-only`。内核参数仍为
`gpu-delay-ms=10000`、`sheng-gpu-metal=2`、`sheng-gpu-addon=1`、
`sheng-gpu-preempt=2`，没有 `gpu-ttbr`。本轮未接触设备，没有新的真机日志、
`Z9/4`、`P7` 或 Metal 阶段证据。

## 2026-12-25 切回 DEVELOPMENT 内核后的首次可归属真机运行与 __stack_chk_fail

核心提交 `5b749c712a840b417ff5311be1eb8258d9e92029` 将 `ios-27.0.1-24A446` 恢复为 `DEVELOPMENT` 内核 (`eccd0492...`, unresolved=0, stubbed=92), 避开 `RELEASE` 专属 `arm_vm_prot_init` TrustCache 位置 panic.

capture `out/captures/20261225-200342-7c7c19f998/` (`7c7c19f9...`, 持久 BootLog `untagged-1e3ede5b`, `boot_id=507436635`) 证明 `MINPRI_KERNEL` (80) 的 `probeThread` 已在 `t=10s` (`gpu-delay-ms=10000`) 真正进入 GPU 路径, 并在 slot 5 留下:
- `X4 GPU m9 gcc=ok cc=ok sm=ok gp=skip io=0 pw11`
- `X5 GMUCTX step 6 running`
- `X6 cx=0022f801>f822f800 gx=0022f801 sv=00000001`
- `X7 SM 002d0406 4c017e18 40000016 v0 R00000000`

紧随其后, 摄像头帧 `full29.jpg` 出现静态致命网格 `0x272d907c` (`"stack_protector.c"` = `__stack_chk_fail()`), 导致 `sheng-log` 停在 `t=10s`, 133.52s 由 CPU1 120s 看门狗拉回 bootloader fastboot. 尚未到达 `Z9/4`, `P7` 或 Metal 发布; 下一轮通过 `___stack_chk_fail` 调用点 LR 钩子锁定栈破坏函数.


## 2026-12-25 修复 D17AP IOAcceleratorES 绑定后实现 Z9/4 + P7 publish=0

capture `out/captures/20261225-201719-4bb47ba013/` (`4bb47ba0...`) 利用 `___stack_chk_fail` LR 钩子在 `full50.jpg` 捕获 `0x4a14d994` (`0xfffffff00a14d990` = `com.apple.kec.corecrypto` 中的 `bl ___stack_chk_fail`), 实锤 `scripts/build-adreno740-accelerator.py` 误用了 `J820AP` (`collection_slide=0x1f000000000`) 的 `IOAcceleratorES` 构造函数地址.

新增 `scripts/ioaccelerator-base-abi-d17ap-24A446.json` 固定 D17AP `24A446` (`d99b7719...`) 的 `IOAcceleratorES` 基类地址 (`gMetaClass=0xfffffff00af02018`, `ctor=0xfffffff009950cf0`, `dtor=0xfffffff009950d60`, `collection_slide=0x0`), 并由 `build-adreno740-accelerator.py` 强制校对 `kernelcache_sha256`. 重建 candidate `be40383ee2955779aae591dc280fd093fe25462dddce8db3579f963596f91c8e` 后, `kernel.json` 的 `native_original_branches` 确认两处 `IOAcceleratorES` 分支均指向 `com.apple.iokit.IOGPUFamily`.

capture `out/captures/20261225-203311-175f11bff3/` (镜像 `175f11bff3...`, `sheng-autoreset=80`) 零崩溃跑满 80s, 完整回收 37693 字节持久 `msgbuf.txt` 与 8072 字节 `kernel.rings.txt`:
- `UKE GPU LLCC: mode=2 result=0 step=5 banks=4`
- `UKE GPU C6sent` -> `C10ok R1 I100000 F0 r1c/1c`
- `UKE GPU Z1/4 .. Z9/4 i0.17.2 m0.0.0 a0.1.0 s0 f0` (默认 zap 无延时通过)
- `UKE GPU I0..I4` -> `P0..P6` -> `NativeAdreno: external preflight enabled after GPU publication` -> **`UKE GPU P7 publish=0`**
- `UKE GPU Vulkan: persistent CP counter=1, owned cached coherent=1, H d64/64 a1 r1024/0 w1024/1024 s0 k6 -> on`
- `UKE DCVS: levels=13 floor=500MHz top=1114MHz boot-level=1`
- `[gpu tables] mode 2 aperture 1/0 check 0 | cp 1 cpu 1 made 1 freed 1 live 0 peak 1 fail 0`
- `[gpu recovery] hangs 0 restarts 0 failed 0`, `[fence wait] calls=1 timeouts=0`, `[fence page] dram: ca 8 0 8`

因 `launchd` 在 `cs_native4k_prepare` 消耗约 68s, 本轮在 `init-exclavekit` 处到达 `sheng-autoreset=80` 复位, 尚未进入 `backboardd` 与 `SpringBoard`. 下一步放宽复位窗口至 180s 实测 `backboardd` / `SpringBoard` / `NativeAdrenoMetalV2` 加载与 `scanout prepare`.

## 2026-12-26 Phase 3 突破: NativeAdrenoMetalV2 全链路加载、PAC 修复与真机硬件 Metal 渲染上屏

在 180s 复位窗口下依次定位并解决了 4 个用户态图形栈卡点:

1. **addon 挂载 `mount=5/0` (`zzy-native-gpu-addon-mount.patch`)**: D17AP iOS 27 仅包含 `/System/Library/Extensions/AGXMetalG14.bundle` (无 `AGXMetalA10.bundle`). 补丁增加 `AGXMetalG14.bundle` 与 `NativeAdrenoMetalV2.bundle/Info.plist` 回退后, capture `20261225-221959-b772124a88` 确认 `A files=6 wr=6 same=0 fail=0 err=0 mount=5/0` 与 `X6 M a5.0/1.2`.
2. **沙箱放行 (`zzw-native-adreno-sandbox-grant.patch` + `GpuPowerProbe.cpp`)**: 新增通配符 `NativeSandboxGrantProcess="*"` 支持, 放行 `backboardd` 等进程打开 `AGXDeviceUserClient` (`0x4147`).
3. **`dyld` 拒载 `mis-aligned LINKEDIT string pool`**: 通过最小 67 KiB dummy 插件验证 `bindfs`/`ldid`/trustcache 全链正常 (`20261226-005347-76363c7edb`), 再用 `open("/private/var/root/DLERR_...", O_CREAT|O_WRONLY)` 沙箱拒绝日志外带 `dlerror()` (`20261226-011011-27fcdcddf8`), 捕获精确错误 `mis-aligned LINKEDIT string pool, fileOffset=0x00D50C64`. 根因是 Linux kxbuild `strip -x` 输出奇数个 4 字节 indirect symbols 导致 `LC_SYMTAB.stroff % 8 == 4`. 去除 `strip -x` 并断言 `stroff % 8 == 0` 后, capture `20261226-011715-54ce1a8411` 首次完成 14.3 MB `NativeAdrenoMetalV2` 完整加载与 `0x4147` 建连, 彻底消除旧 `signal=10` (`EXC_ARM_DA_ALIGN`) CPU 合成崩溃.
4. **arm64e `NSConstantIntegerNumber` 未签名 `isa` PAC 异常**: capture `20261226-020110-787cc5b5f4` 通过 `BootProcessProbe.c` 转储 `[pac-regs]` / `[pac-bt]` / `[pac-mem]`, 锁定崩溃在 `nm_v2_air_cache_dir` (`attributes:@{NSFilePosixPermissions: @0700}`) -> `___NSSingleEntryDictionaryI_new + 176` -> `_objc_msgSend + 24` (`autda x16, x10`). 根因是开源 `clang` 为编译期常量 `@0700` 生成了未签名 `bind24` (`_OBJC_CLASS_$_NSConstantIntegerNumber`, `0x00cfbd48`). 编译 `NativeAdrenoMetalV2.mm` 时加入 `-fno-constant-nsnumber-literals -fno-constant-nsarray-literals -fno-constant-nsdictionary-literals` 后未签名 `NSConstant` fixup 归零.

capture `out/captures/20261226-020958-b0a21ccced/` (镜像 `b0a21ccceda18908497b636d482da018dd9da47119532b8cd2ec21579c5fc710`, 插件 CDHash `08135cb308aa65b93037b8dd10f9fe37f0f0fbd2`, `stroff=0xdaad18 mod8=0`, 持久 BootLog `untagged-1dde72ad`, 91 slots, 180s):
- **`backboardd` (pid 65) 与 `SpringBoard` (pid 30) 全程零崩溃, 零 PAC violation.**
- **Adreno 735 成功执行 4 轮真实 `backboardd` Metal 渲染 pass**: `[gpu ibs] submissions=5 ibs=5`, fences 9..12 (6004..6084 字节 PM4 IB), `[fence wait] calls=4 timeouts=0` (`outer waits=3 us=91`), 0 hangs / 0 faults.
- **双交换链 IOSurface 导入与显示上屏生效**: `[import] alive=2` (`0xd80000` x2), **`X5 S backboF1 x125 c124 f0 l6/0 g30 u0`** (125 次 swap, 124 次完成, 0 失败, 30 帧 GPU 渲染输出到帧缓冲).

下一步: 在 `ios-27.0.1-24A446` 启用 `cshash-native4k-lazy.patch` (`cs-lazy=1`) 消除 `launchd` ~68s 启动耗时, 并使用摄像头采集长程启动画面验证 `SpringBoard` 完整桌面与触控交互.

## 2026-12-26 · iOS 27.0.1（24A446）Hello 与触控

- **Hello / Setup**　实测人员报告 `20261226-100243-cb03916513` 进入 Hello / Setup，SpringBoard、backboardd 和内核均无崩溃。本地只保留该镜像及入口元数据，无法复核原始画面和全程日志。修正 `build-peridot-entry.py` 的 ADT 合并后，回读镜像确认 `vmm-present=1` 和 `sleep-disabled=1`。
- **触控**　`20261226-123509-daa0dabf2f` 记录了 `tp:smmu a3 s5 b70`、`tp:dma 8d05e8000 8d05e7000`、`tp:fts 5672 fw 2b` 和 `peridot-hid: IOHIDEventDriver matched touch service`。后续 `20261226-133242-137a998af2` 在 443.91–443.95 秒记录 `tp:c1` 至 `tp:c5`，三次 `hid:tx` 均为 `r=0 e=3`。报告提交成功，边沿钩子已安装。驱动匹配证据来自前一轮。
- **长程运行**　后一轮 BootLog 的 boot ID 从基线 `500393923` 变为 `508403896`，窗口摘要变化，561 秒内 273 个连续槽位，写入错误为 0。末次采样中 SpringBoard、backboardd 和 Setup 均在运行，保留日志未见前两者崩溃或内核 panic。GPU 提交 1334 次，回收 1323 次，284 次围栏等待均未超时，另有 2 次挂起和 2 次重启，重启失败 0 次。
- **无网格重打包**　`137a998af2` 的 `full250.jpg` 和 `full373.jpg` 仍有绿色网格。复用现有内核生成 `7646316351`，回读确认 `NO_DISPLAY_GRID` 使 `show_grid` 保存看门狗状态后直接跳到 `park`。摄像头未能取帧，新镜像尚未启动，需在同一轮核对无网格画面和 Setup 手势反馈。

## 2026-12-26 · iOS 27.0.1（24A446）无网格画面与触控实机验证

采集 `20261226-145609-db7f0ace07` 使用镜像 `db7f0ace071f94b00f46f18ca7e60e57b9e9fef7ccbaa3696362218a17aa1dca`。入口记录为 `no_display_grid=true`，`native_exec_layout` 为 `old=0xfffffff007310000`、`new=0xfffffff00a17c000`、`size=0xa18000`。

- **界面与触控**　`full500.jpg` 中的 iOS 界面没有绿色调试横条或方格。用户确认设备能响应触控。当前采用单核 `cpus=1` 和 CPU 复制帧缓冲，交互仍有明显延迟。
- **持久日志**　`untagged-1da43e8e` 通过启动前基线比对和报告解析。运行 561 秒，保留 259 个槽位、259 轮，写入错误 0 次。末次采样中 SpringBoard（PID 30）、backboardd（PID 50）和 Setup（PID 166）均在运行。
- **HID**　`msgbuf.txt` 在 538.848–538.885 秒记录 `tp:c1` 至 `tp:c5`，`hid:tx 1` 至 `hid:tx 3` 均为 `r=0 e=3`。195 份 HID 报告均返回 `kIOReturnSuccess`。本轮最多同时记录一指。
- **GPU**　`[gpu recovery] hangs 0 restarts 0 failed 0`，`faults ended 0`。提交和回收计数见下方。

```text
[hid] events 0 0 1 0 0 0 195 1 results 0 0 0 0 0 0 0 0
[touch edge] installed=1 contacts=25 from_edge=1 skipped=0 install=3/220/256
[touch multi] reports=0 max=1 lifts=25
[gpu ibs] submissions=2367 ibs=2367
[swap stats] validated 1661 copy 1661 retires 1661
```

## 2026-12-26 · 跳过向导、锁屏上滑解锁与帧率瓶颈实测

- **跳过向导与锁屏基线（`20261226-153442-e489940303`、`e489940303`）**：使用保留 UUID 的跳过向导易失 Data 种子（`scratch-data-skip-setup.img`，SHA-256 `f186c2e959012e59264bbf656623c27e5bc1733b408848a350bd61967ac92d8c`）、`vsync=60`、`--no-display-grid`。`[U] Setup: absent`，用户确认进入锁屏页；但 `RGBA16F`（`25936K`）整帧 `offer/done` 仍为 88–92 ms，`backboardd` 单核 A520 占用 `914/1000`。
- **配对重基与归档缓存修复**：
  - 修复 `rebase-pairing-pin.py` 中直接修改 `pin` 而未写入 `merged` 的缺陷（Round 3 初版 `5aedb2b7d1` 因 336 个函数/14 个数据项未重定址而早挂）；重基后 `20261226-163817-354bd819df`（`354bd819df`）顺利跑满 422s，完成 961 次 GPU swap，`convertHalfRows` 压至 `13.6 ms`，`flush_dcache64` 耗时 `56.7 ms`，整帧 74–76 ms。
  - 修复 `scripts/build-gop-legacy-display.py` 归档跳过条件（原仅校验文件名与 `cpp_cached >= 10`，只改单文件时不会重建 `libNativeLegacyDisplay.late.a`），改为按对象 SHA-256 校验。
- **`vmm-present=0` 对照（`20261226-165052-9570df4607`、`9570df4607`）**：表面切换为 `13824K` `BGRA8888`，`offer/done` 降至 35–36 ms（576 次 swap）；但 GPU 提交从 962 次降至 8 次，暂未更改 `board.toml` 默认 `vmm-present=1`，待后续补充用户上手画面确认。
- **解锁上滑与单屏障 `dc civac`（`20261226-172657-704b6dfe68`、`704b6dfe68`）**：`NativeHidInput.cpp` 将 `kEdgeY` 从 48 提至 200 px；实测 `[touch edge] installed=1 contacts=9 from_edge=5 skipped=0 install=3/220/256`，`tp:c1 → hid:tx 1` 约 `0.37 ms`，用户确认**可解锁并滑动，但非常卡顿**。`fb-half` 实测 `m=0.26 ms`、`f=54.8 ms`、`c=14.1 ms`、`fm=1`，证明 55 ms 瓶颈是 A520 对 26 MiB 执行 `dc civac` 的带宽（而非 `_kvtophys` 与逐页屏障开销）。
- **`dc ivac` 权限故障（`20261226-173757-d1f7607efd`、`d1f7607efd`）**：`fb-flush=2` 在 `kIOMapReadOnly` 映射上执行 `dc ivac` 于首帧 `113.8s` 触发权限异常；改为可写映射后（`20261226-184824-2b1c3da385`、`2b1c3da385`）稳定运行 `421s`（558 swaps、561 GPU IBs、`73–77 ms/frame`），`fb-half` 实测 `m=0.26 ms`、`f=53.6–54.4 ms`、`c=15.0 ms`，较 `dc civac` 仅省约 1 ms。
- **`fb-flush=3` 无刷缓存对照（`20261226-185711-a4a17768fa`、`a4a17768fa`）**：跳过 cache 维护后 `f=0 us`，但 `c=` 从 `14.1 ms` 暴涨至 `74.5–75.4 ms`（`offer/done` `78–86 ms`，仅 `130` 次 swap，首帧仍在 `115.8s`）；用户确认**太卡基本无法操作**。结论：跳过 cache 维护只是把冷 DRAM 读取延迟转移进 `convertHalfRows`，已放弃该方向。
- **EPSS 读数与升频开关**：Android 实机读出 `policy0`（cpu0-2 A520）`364.8–2016 MHz`、`policy3`（cpu3-6 A720）`480–2803.2 MHz`、`policy7`（cpu7 X4）`480–3014.4 MHz`。已在 `package/PeridotPower.cpp` 新增默认只读的 `peridot-cpufreq` 开关（`0`=仅打印 `REG_DOMAIN_STATE 0x20`/`REG_PERF_STATE 0x320` 与 LUT、`1`=domain0 升至最高、`2`=全 enabled domain 升至最高、`100..4000`=domain0 MHz 上限），并清理 `ArmCpu.cpp` 中的临时 `smp-die` 调试代码。
- **SMP 早挂定位补充**：审查 `package/PeridotPower.cpp:101` 确认 `sheng_pmgr_run()` 在 `cpus != 1` 时主动执行 `panic("PERIDOT_PMGR_MODE")`，解释了此前移除 `cpus=1` 的 `smp=1`/`cpumask=0x81` 测试未进入 `sheng-log` 的原因。下一步优先实测 EPSS 升频与 `vmm=0`（`BGRA8888`），SMP 后续再恢复验证。

## 2026-12-26 · 离线推进: SMP(7 核 + CPU1 看门狗) 与桌面黑屏根因定位

### SMP 启用(未上机, 已构建并通过 archive-only 校验)

- **早挂根因**: `package/PeridotPower.cpp` 的 `sheng_pmgr_run()` 原来要求 `cpus == 1`, 否则 `panic("PERIDOT_PMGR_MODE")`; 该函数在 `bsd_init` 阶段早于 `sheng-log`, 所以此前所有 `smp=1` / `cpumask=...` 尝试都只看到"进不到 sheng-log"。
- **代码改动**:
  - `package/PeridotPower.cpp`: 接受缺省或正数 `cpus=`(只拒绝 `cpus=0`), 并保留 `originalParent` 重复调用检查(`panic` 条件去掉 `originalParent` 后第二次进 `sheng_pmgr_run()` 仍会被后面的 lookup/ABI 检查拦住)。
  - `board.toml`: 去掉 `cpus=1`, 加入 `smp=1`、`armcpu-spi-ipi=1`、`armcpu-self-ipi=1`、`armcpu-edge=1`(SM8635 SGI 不通 GIC, IPI 用 SPI 1004+core 软件挂起; secondary 在 `initCPU` 发 self-IPI 清 `SIGPdisabled`; 最后一个 secondary 调 `ml_cpu_init_completed()` 建 Edge 调度矩阵)。
  - `scripts/peridot-timed-test.py`: 白名单补 `armcpu-edge=1`(其余 SMP 参数与 `smp=1` 时不期待 `cpus=1` 的判定原本已在)。
  - timer 构建由 `build-peridot-entry.py` 自动追加 `smp-skip-cpu=1`(已有分支): **CPU1 仍归 `peridot-timer.S` 的看门狗循环**(DAIF 屏蔽中断, 440s idle / 480s absolute), 在线核为 cpu0 + cpu2..7 共 7 个; `ml_parse_cpu_topology` 仍报 `num_cpus=8`, `ArmCpu::probe` 跳过 CPU1 并以 `started + 1 + skipped >= num_cpus` 收尾。真正 8 核需要非 timer 入口(当前 `--fileset` 路径强制 `--timer`, 暂不可用), 待恢复非 timer 启动方式后再做。
  - 内核命令行: 原始 46 项 962B, 加 SMP 后 1014B 超过 `payload.py` 的 1000B 上限; 本轮构建用 `--trace-role3 "" --trace-role4 ""` 省掉两个焦点进程参数(约 -38B), 总长 974B。上机调试进程栈时再按需换其它可省参数。
- **构建链路坑**:
  - 改 `package/PeridotPower.cpp` 会改变 native kernel 的布局(pairing 的 native 地址整体位移 8 字节), pin 的 `native_sha256` 随之失效, `unixnu kernel` 的 prelink 步骤会静默拒绝安装 pin, 新 `kernel.macho` 的 ApplePMGR 被 stub, entry 构建报 `Root requires a linked peridot power provider and --data-ramdisk`。处理: 用 `scripts/repair-pairing-map.py --fresh <新 kernel.map.json> --apply` 重基(本次 9543 函数 / 794 数据, `auth_got_bad=0`), 再跑 `helpers/peridot-tree-kernel.sh`(带 `ensure-pairing-pin.py` 的版本)。
  - `helpers/aligned-pack/entry-root/board.toml` 是 /mnt/f 仓库的**副本**(脚本硬链接但 board.toml 不是), 改完要同步到 entry-root 再构建。
- **产物**: `out/artifacts/driver-fileset/unmappedPanic-3s-timer-wd440-480-8-trust-ufs-root-data-gpu-smp7-edge`(kernel `d76d87f0223870dc…`, image sha256 `2f52b2be1ea02e4e27b6e15dba53eb0bd9307b57b68365975aaf324abf824b62`, 102,928,384 B, kernel_args 974B), 已通过 `peridot-timed-test.py --archive-only`(`boot-inputs/2f52b2be…`)。上机时重点看: 各 secondary `armcpu_smp_step` / `armcpu_smp_fail`, `ml_cpu_init_completed` 是否到达, 以及 CPU2..7 注册后是否出现 scheduler/定时器异常。

### GPU/桌面黑屏: 根因与阻塞

- 日志证据: `[gpu clients]` 中 `iconservicesagent` 反复 1/0/1、4/0/4; msgbuf 有 `Autobox: iconservicesagent(85) deny(1) syscall-mig 115` 与 `Corpse allowed 1 of 5`; `package/BootWatchdogPolicy.c:30` 注释明确 `iconservicesagent also dies in CI::GLContext::init, but disabling it leaves the icons missing (seen on hardware), so it stays enabled` -> 图标服务在 CoreImage 初始化处崩溃循环, 桌面图标生成不出来, 表现为"桌面大多为黑色"。
- 参考仓库解法: uke/sheng(同 24A446) 给 launchd 服务缓存里 `com.apple.iconservices.iconservicesagent` job 注入 `FORCE_SOFTWARE_RENDERER=0`、`CI_ENABLE_METAL_GPU=0`(uke `scripts/build-icon-service-cache.py` 把系统原 `launchd.plist` bplist 原位改 EnvironmentVariables 并用原 `.sig` 的 CodeDirectory 布局重签 adhoc; XNU 侧 `uke-icon-services-cache.patch` 用 bindfs 把 xpc 目录挂到 `/System/Library/xpc`, 可见原文件 + own 覆盖的 `launchd.plist`/`.sig`); uke 真机报告加 env 后 iconservicesagent 走 Adreno Metal 完成 149 draws、冷缓存启动桌面图标完整。
- **当前阻塞**: 本机 24A446 OS 镜像(`dmg/043-69323-664.dmg`)里 `/System/Library/xpc/launchd.plist`(2,475,926B) 与 `launchd.plist.sig`(19,661B) 的 extent 指向 7.76GB/7.65GB 处且全为 0 字节; libfsapfs 与 apfs-fuse 两种实现读到的都是 0; SystemCryptex dmg(`043-70208-711.dmg`)内含 `/System` 子集(framework 等)没有 `xpc` 目录。`foreground_user_endpoints.plist`/`extensions.plist` 用 compression method 9, pyfsapfs 不支持。原始未改的 launchd.plist 拿不到, 无法生成重签后的服务缓存。
- 另: 在 LaunchDaemons 目录单独放改过的单服务 plist 不可行——iOS 27 launchd 读 `xpc/launchd.plist` 服务缓存, 目录扫描只在缓存读取失败(no_cache 分支)才走。
- 待手机恢复/拿到有效 launchd.plist 后: 移植 uke `build-icon-service-cache.py` -> peridot `scripts/`, 新增 XNU 补丁在 `native_gpu_addon_mount` 处加 `/System/Library/xpc` 挂载(scratch+0xa00 空闲), `scripts/pack-native-metal-addon.py` 增加 `xpc/launchd.plist` + `.sig` 条目并把其 cdhash 写进 owner trust, 重建 kernel/entry 后验证。

### SMP 真机结果 (2026-12-26 晚): smp-skip-cpu 的卡死真因与 7 核/8 核两条路径

- **p9 探针未命中(Android elapsed=151.62, watchdog 120s)**: `--reset-after _IOKitInitializeTime` 在 `_bsd_init` 中挂在调用内; 结合 `ml_cpu_init_completed() -> sched_cpu_init_completed()` 的实现定位: `check_all_cpus_are_done_starting()` 对 `processor_array[1]` 调 `processor_wait_for_start()`, 而 `smp-skip-cpu=1` 让 ArmCpu::probe 直接 return nullptr, CPU1 从未 `processor_boot()` -> `panic("processor_boot() missing for cpu 1")`; 该 panic 发生在 boot 线程于 IORTC `waitForService` 睡眠后、辅助线程(processor_start 包线程)真正运行并集齐 started 计数时, 所以 Probe 表现为 IOKitInitializeTime 不返回。
- **timer 构建的合法 7 核做法**: XNU 原生 `cpumask=0xfd`(bit1=0 排除被 peridot-timer.S 占用的 DT cpu1), `ml_parse_cpu_topology` 把其余 7 核压缩重编号 0..6, `logical_cpu_max=7`, `logical_cpu_id` 搜索按 phys 匹配, GIC redistributor/IPI 走 affinity/logical 索引不受影响; 不再需要 `smp-skip-cpu=1`(build-peridot-entry.py 检测到 board kernel_args 里的 `cpumask=` 就不再自动追加)。实测 image `7a13ef51…`(wd90/120, sheng-autoreset=80): msgbuf 出现 `arm_cpu_init(): cpu 2/3/4/5/1/6 online`, 进用户态、BootLog 41 slots 写入、`sheng-autoreset=80` 在 elapsed=104.34s 复位回 fastboot; SpringBoard/backboardd 已起, 80s 快照 `[gpu clients]` 空、`[gpu ibs] submissions=1`(单核正常启动 2367), 因首帧在 ~116s, 这一轮还没到渲染阶段。
- **8 核(无 timer, `--panic-only`)**: timer 必须占 CPU1, 8 核需去掉定时看门狗(失去早期自动复位, 进 BootLog 后由 `sheng-autoreset` 兜底); `build-peridot-entry.py --fileset --panic-only` 走 `--panic-screen --no-reset` 入口(无 caller grid/progress grid)。board.toml 去掉 cpumask 后实测 image `c9547491…`(sheng-autoreset=200, sheng-diag-export=150): fastboot 启动 → elapsed=248.16s 自动复位回 fastboot(说明 BootLog writer 在 ~48s 启动; 非 timer 镜像没有 IORTC 1s 上限补丁, 比 timer 镜像 ~24s 晚约 20s) → 回读持久日志: 100 slots, t=201s 时 launchd/backboardd/SpringBoard 角色采样正常, `[gpu clients]` 有 backboardd/cameracaptured/SpringBoard(3 client, 6 IB 提交, `[gpu methods] 6:7/2`), 无 panic 画面; 手动补拍 ~240s 屏幕为全黑(与用户描述的黑屏桌面一致)。该轮 msgbuf 128KB 环已被刷掉, 尚无 `arm_cpu_init()` 逐核 online 直接证据, 需再跑一轮早导出(如 sheng-diag-export 30 / 早期 slot)确认 8 核全部上线。
- **测试脚本放宽**: `peridot_recovery.recovery_timing()` 允许无 CPU1 watchdog 的条目仅靠 `sheng-autoreset` 复位(host_deadline=autoreset+150); `peridot-timed-test.py` 接受 `secondary_timer_seconds in (None,60)`、`reset_delay_seconds in (0,60)` 及无 `progress_grid` 的 panic-only 条目(checkpoint=`unixnu_fileset_unmapped:before panic #1`)。
- **8 核逐核上线直接证据**(2026-12-26 22:07, image `eb52a8b2…`, `--sheng-diag-export 5 --sheng-autoreset 60`, 8 核无 timer): 早导出 msgbuf(`20261226-220726-eb52a8b249`, 50,205B)显示 `cpu_start() cpu: 0..7` 共 8 行、`arm_cpu_init(): cpu 3/4/5/6/1/2/7 online` 共 7 条(逻辑 1..7 + boot CPU0 = 8 核全部上线), 紧随 `resume_cluster_powerdown_locked>calling sched_update_powered_cores to resume powerdown`(即 `ml_cpu_init_completed()/sched_cpu_init_completed()` 已执行), 无 panic/assert; 17.24s→47.24s 的 30 秒停顿是 IORTC `waitForService` 完整超时(非 timer 镜像没有 1s 上限补丁, 所以比 timer 镜像慢 ~20s), 47.67s `NativeUfs: published SystemOS`, 48s 前后 BootLog writer 启动, elapsed=107.94s 自动复位回 fastboot。该轮只覆盖到 log t=60s(用户态刚起步), 8 核下 GPU/黑屏结论沿用 200s 那轮(c9547491: 3 client/6 IB/2 fence timeout, 屏幕全黑)。
- **8 核 10 分钟长跑与 boot-args 就地修改**(2026-12-26 22:18, image `3b651a62…`): 新增 `scripts/peridot-set-boot-args.py`, 启动镜像里的 kernel_args 是明文 TOML 中的一段字符串, `--set sheng-autoreset=600 --set sheng-diag-export=500` 几秒完成等长就地替换并刷新 entry.json(`image_sha256`/`sheng_autoreset_seconds`/`sheng_diag_export_seconds`), 无需重跑 build-peridot-entry.py; 实测从 `smp8-panic`(200s) 直接派生出 `smp8-10min`(sha `3b651a62e565bf45d40e07c1e515b6a3ee35e27a613046e42b79e544b81230fd`)。fastboot 启动后 elapsed=648.12s 自动复位回 fastboot(BootLog writer 启动开销 ~48s), 回读 300 slots 至 t=600s(heartbeat seq=3900, sleep_begin 300 轮, errors=0), t=500s 的 diag(diag.bin 20,505B)成功导出, msgbuf 到 647.8s 仍有 fb-half 与 launchd 子进程活动, 无 panic; 复位后自动重启回 Android slot_b。顺带修 `peridot-trace-report.py` 的 `_int_value` 兼容 `st=d` 单字母十六进制线程状态码(此轮 slots 首次出现)。

## 2026-12-27 · 跳过 Setup、CPU-only icon-service 缓存与可操作主屏

- **白屏定位为 Setup 引导页**：此前 `f52f20cd8a` 等测试仍用 `old-EFI__UniXNU__Payloads__scratch-data.img`（`skip_setup=False`，SHA-256 `20539044…`），解锁后进入 Setup 首屏白屏，并非 SpringBoard 卡死。改用同 UUID 的 `scratch-data-skip-setup.img`（`f186c2e9…`）后，`20261227-014251-d6cc28a475` 可直接进入主屏；但 Apple 原生 0/0 缓存在该轮仍使 `iconservicesagent` 15 次崩溃（`15/0/15`），桌面图标与壁纸缺失，只剩黑底和空白底栏。
- **CPU-only 图标服务修复**：参考 asteroids 的 `FORCE_SOFTWARE_RENDERER=1`/`CI_ENABLE_METAL_GPU=0`，在 macOS runner 产出的 Apple 二进制 `launchd.plist` 上原位修改 `EnvironmentVariables` 对象引用：`d2 47 8b 47 8c 0a 4c 0a 4c` 中第二个 value ref 由 `0a 4c` 改为复用现有字符串 `"1"` 对象的 `03 22`，保持文件长度与 Apple `plutil` 序列化结果不变，不重新序列化。配合启动参数 `launchd_unsecure_cache=1`，`launchd_cache_loader` 走未签名直送路径，因此无需重签 `.sig`/trust cache。产物为 `out/icon-services/xpc-merged-24A446-macos-cpu/launchd.plist`，重打包 `out/native-metal-build-icons-macos-cpu/gpuaddon.bin`（SHA-256 `6982de123e65f2db87f743e735931359fc360f23045c17db112159977e9a9fef`），入口镜像 `27c82a426457b4a0c17e0e0b080c25dbea9b2a8cd52ce2c97925c34d39c51422`。
- **真机验证 `20261227-015550-27c82a4264`（uptime 438s 持久日志）**：`[gpu clients] backboardd 1/0/0, cameracaptured 1/0/0, WidgetRenderer_Defa 1/0/0, iconservicesagent 1/0/0`，`[metal askers]` 各 1 次，`iconservicesagent` 从 15 次崩溃循环降为 1 次请求、0 崩溃；锁屏壁纸、时钟与日期成功渲染，用户确认主屏可操作、图标可见、设置应用可打开。仍明显卡顿：`[gpu recovery] hangs 1 restarts 1 failed 0`、`[fence wait] calls=1487 timeouts=391`、`submissions=1097`、`validated=1045`，下一步需定位 fence timeout/GPU recovery 与 CPU-only 渲染的耗时来源。
- 注：原位改写的 plist 已不再匹配原 `.sig`，仅适用于 `launchd_unsecure_cache=1` 调试路径；正式路径仍应在 macOS 上用 Apple `plutil`/`codesign` 重新生成并更新 owner trust。

## 2026-12-27 07:07 probe-unstripped round (ac6b933a / addon b3c6da8d / plugin 764f27ea)

- Build root cause confirmed: the current worktree build script still ran `strip -x` on the plugin executable. Restoring the fix (`NM_SKIP_STRIP` then making unstripped the default, plus `-fno-constant-nsnumber-literals -fno-constant-nsarray-literals -fno-constant-nsdictionary-literals`) and replacing the two `@0700` literals with `[NSNumber numberWithInt:0700]` removed `__objc_intobj` / `_OBJC_CLASS_$_NSConstantIntegerNumber`; with all symbols retained, the old working addon `6982de12...` / plugin `08135cb3...` is reproduced exactly. Stripped builds (4829e62a, ec092d3b) never loaded the plugin on device; the unstripped probe build does.
- Successful capture: `out/captures/20261227-070719-ac6b933acd` (persistent `untagged-369bb824`), entry `ac6b933a...`, kernel `16d27867...`. First home screen visible with dock and placeholder icon; `[metal table]` shows `init done`, `publish=ok`, `w=d16@0:8 b=v28@0:8^v16B24 cls=1`, `sup=1`, `hooks=1`, `state=1 dev=1` — the UkeFramePacing hook installs with matching vtable encodings.
- Graphics stats: `[gpu clients] backboardd 1/0/0 s0 4160M r0 cameracaptured 1/0/0 s1 4112M r0`; `[metal askers] backboardd:1 cameracaptured:1`; `[gpu ibs] submissions=13 ibs=13 max=1 over16=0`; `[direct scanout] flips 10 mapped 18 mapfail 0 max 14338us mean 10130us`; `[swap stats] validated 10 kicks 28 refused(in flight 0 not ready 0 no head 10 latch 0) fence waits 6 copy 0 blank 0 flips 10 latches 10 retires 10 slow 0 max depth 1`; `[fence wait] calls=15 timeouts=2`; `[gpu recovery] hangs 0 restarts 0 failed 0`. No crash after `[metal table]`; `[gpu clients]` lacks iconservicesagent/WidgetRenderer, matching missing icons, and this kernel run has `sheng-gpu-preempt=0` / `fb-bgra=1 sheng-dpu-scanout=2 dpu-scanout=2` versus the older `76078cb7` 015550 run that had 1045 swaps and icons.
- Unresolved: home remains static after ~10 flips (no continuous UI animation), synthetic 230s swipe only logged `hid:tx 1/2/3 r=0 e=3` with no visible change in grid285/350; periodic tap/swipe injection needed to measure 120fps. Hardware DoD (power/battery, keys, camera, haptics, audio, USB) and launchd `/etc/group` hot path remain open; toolchain script fix lives at `/home/sypw/refs/unixnu-uke-clean/scripts/build-native-metal-ios27.py`.

## 2026-12-27 · 双 ring 抢占 1.31s 卡顿的根因结论（供后续优化引用）

- **直接原因链（capture `20261227-032210-bf44b858d0`，`sheng-gpu-preempt=2`）**：一次抢占切换本身耗时 310ms（`latest.txt:293` `last 310018us`；`drivers/Adreno740/NativeAdrenoPreempt.cpp:218-222` 的 `last_us = trigger→complete`，正常应为 µs 级）；切到 ring1 后作业不再前进，hangcheck 以 500ms 周期采样且需 observed fence 不变 + CP 寄存器无进展才判 hang（`NativeAdrenoPublish.cpp:494-502`、`NativeAdrenoSubmit.cpp:1461-1466`），直到 `us=152135436` 才报 hang #1（`msgbuf.txt:226`）；fence wait 超时本身不触发 recovery（`NativeAdrenoSubmit.cpp:1311-1316`）。recovery 全程仅 2.38ms（`152.136865→152.137915`，含快照、busHalt/LLCC/CP init、释放 guilty job，replay=0/restarts=1）。等待该 fence 的 `WaitFence` 走外层睡眠、靠 GPU 中断/完成唤醒（`NativeAdrenoPublish.cpp:1161-1232`，NativeMetal 调用方给 5s deadline），直到 recovery 把 fence 标 completed 才醒 → outer waits=1848、longest=1312555us。`0.310s + 1.0s + 2.4ms = 1.3124s`，与 1.3126s 差 0.15ms，即等待时间几乎全部来自「等切换完成 + 等 hangcheck 发现」，reset 可忽略。
- **与双 ring 的关系**：hang 发生在唯一一次切到 ring1 之后，`dead=4` 是后果不是原因；recover 判定肇事 job 在 ring1 → `markPreemptDead(4)`（`NativeAdrenoSubmit.cpp:1533-1534`），此后永久弃用 ring1、不再切换，余下时间都在 ring0 跑完。`fence=1` 是 ring1 本地 next fence（ring1 完成值 0→1，`NativeAdrenoPublish.cpp:517-518`），不是全局 fence；真实肇事作业为 ring1 的 fence 11。`20261227-025529`（preempt=2）同模式复现：唯一 1 次切换后 2 次 hang，均 guilty ring1、dead=4，最长等待 1.021s/1.341s。
- **规避与后续修复**：当前启动参数固定 `sheng-gpu-preempt=0`（单环），`20261227-033138` 轮已证实 `[gpu recovery] hangs 0 restarts 0 failed 0`、最长 fence wait 5169us；上游 drm/msm `a6xx_preempt.c` 在抢占初始化失败时也降级 `nr_rings=1`。若将来恢复双 ring：先降到 mode 1（仅低优先级/后台进 ring1），把切换看门狗与上游 10s 常量对齐、失败时不直接整卡 restart+弃 ring1，并重点查 `driveSwitch/nudge`（`NativeAdrenoSubmit.cpp:535-588`）与 `completeSwitch/restoreWptr`（`603-621`），同时在无进展的 ring1 fence 第 1 次采样（~500ms）即触发 recovery，把上限压到 ~0.5s。
