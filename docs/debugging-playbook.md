# peridot UniXNU iOS 27 最优化调试与修改手册

本文档是持续演进的操作手册, 记录经真机与主机构建验证的高效定位, 修改, 构建与验证路径. 只要发现更优路径, 随时更新本文档.

## 1. 安全边界与真机会话铁律

- **仅临时启动**: 始终只用 `fastboot boot`, 严禁 `fastboot flash`, 不改动 `super`, `userdata`, `vbmeta` 或永久启动分区.
- **唯一入口**: 所有真机测试统一通过 `scripts/peridot-timed-test.py` (工作目录必须是 `UniXNU-peridot` 根目录, 否则相对路径 `out/logs/unixnu-install.log` 会找不到).
- **串号与摄像头**: `peridot` 串号 `cbaedb69`; 连接摄像头时附带 `--camera scripts\peridot-gridcam-hd.py --persistent-report`, 保留每轮完整帧与持久 BootLog, 绝不合并两者的投票.
- **判断硬复位 vs 菜单冻结**:
  - BootLog 未变化只说明 XNU 尚未到达 `sheng-log` 写入阶段, 不代表设备没重启.
  - 摄像头里残留的 UniXNU 菜单是旧 framebuffer 内容, 不是菜单冻结.
  - 通过 `adb shell getprop persist.sys.boot.reason.history` (出现 `bootloader,<ts>`) 与 `vendor.minidump.crash_reason` (`other_hardreset`) 判断是否真正发生过内核启动与复位.

## 2. 快速定位早期内核挂点 (二分法)

当新镜像在写入持久 BootLog 之前就触发看门狗复位 (例如 `wd90/120` 下约 150s 回到 Android, 其中 120s 为 CPU1 绝对看门狗 + ~30s Android 启动):

1. **利用 `--reset-symbol` 做函数级二分**:
   - `scripts/build-peridot-entry.py` 支持 `--reset-symbol <sym> --reset-symbol-in <caller>` (不带前导下划线), 在 `<caller>` 调用 `<sym>` 返回后立刻触发 PSCI `SYSTEM_RESET`.
   - 正常到达并复位的轮次约 **53-57s** 回到 Android (`~20s` bootloader/内核前期 + `3s` 延迟 + `~30s` Android 启动); 未到达则在 **150s** 左右由 120s 绝对看门狗拉回.
   - 关键里程碑链: `mmu_enable` -> `arm_init` -> `PE_init_platform` -> `cpu_init` -> `processor_bootstrap` -> `arm_vm_init` (`vm_set_page_size` -> `arm_vm_prot_init` -> `set_mmu_ttb_alternate` -> `set_mmu_ttb` -> `pmap_bootstrap`) -> `kptimer_curcpu_up` -> `PE_init_cpu` -> `machine_startup`.
   - 注意调用顺序: 不要先测靠后的调用点再误判前置函数正常, 先用 `llvm-nm` + 直接解码 `bl` 指令列出函数内完整调用序列再二分.

2. **排查 DEVELOPMENT vs RELEASE 差异**:
   - 所有正常进入桌面的 UniXNU OS profile (`ipados-27.0.1-24A446`, `macos-27.3-26C5035r`, `ipados-26.5.2-23F84`, `ipados-17.7.11-21H461`) 均以 `DEVELOPMENT` (`build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf`) 作为 `kernel.prelink.kernel`, 而 `fileset-reference/mach.release.bcm2837.unstripped.noctf` 只用于 `--fileset-reference` 符号对齐.
   - **已知致命陷阱**: 若误将 `kernel.prelink.kernel` 指向 `RELEASE` 内核, `osfmk/arm64/arm_vm_init.c` 的 `arm_vm_prot_init()` 会激活 `#if !(DEVELOPMENT || DEBUG)` 分支, 因 `DarwinBoot` 的 `PlaceImage()` 将 `TrustCache` 放在内核之后 (`trustCacheRegion > segLOWEST`), 触发无条件 `panic("TrustCache region is in an unexpected place")`, 并在 `_panic` 挂钩里静默等待 120s 看门狗.

## 3. WSL 构建与 Pairing-Pin 最优化流程

- **避免 PowerShell -> WSL 引号破坏**: Windows PowerShell 传给 `wsl -e bash -lc '...'` 的多行脚本若含双引号/heredoc 会被 CreateProcess 吞引号. 复杂 WSL 命令一律写成 `.sh` / `.py` 脚本文件再 `wsl -e bash /mnt/...` 执行.
- **保持两份源码同步**: 修改 `UniXNU` (如 `profiles/`, `patches/`, `scripts/`) 或 `UniXNU-peridot` (`scripts/patch-xnu-entry-probe.py`, `scripts/build-peridot-entry.py`) 后, 必须同步复制到 WSL 缓存树 `/home/sypw/.cache/peridot27/port/` 与 `/home/sypw/.cache/peridot27/helpers/aligned-pack/entry-root/pack/`.
- **Pairing-Pin 快速 Rebase (避免重跑掉配对与 ApplePMGR 被 stub)**:
  1. 重建 native 内核后, 先跑一次 Pass 1 `unixnu prelink` 生成新鲜 `kernel.map.json` (供共有函数获取最新 native 地址).
  2. 以同 flavor (`DEVELOPMENT`) 的旧 pin (`aligned-kernel.map.json`) 为基底, 共有 key 取新鲜 native 地址, pin 独有 key 用 `llvm-nm-18` 在新 native 里唯一解析, 同时更新 `inputs.native_sha256` 与 **`reference_sha256`** (注意: 若漏更新 `reference_sha256`, `emit_prelink.py` 会直接丢弃缓存 map 并退回 ~427 stubbed!).
  3. 同步写入 `aligned-kernel.map.json`, `kernel/kernel.map.json` 和 artifact map 后再跑 Pass 2 `unixnu prelink`, 验证 `unresolved closure references: 0; stubbed functions: ~92`.

## 4. 真机迭代节奏优化

- **快速验证轮 (默认)**: 打包时设 `PROBE_SHENG_AUTORESET=80 PROBE_WD_IDLE=90 PROBE_WD_MAX=120`, 兼顾 65s 诊断导出 (`sheng-diag-export=65`), 完整持久 BootLog 刷盘与 80s 自动回 Android, 单轮闭环 ~2 分钟.
- **长程桌面/图形轮**: 确认早期启动与核心守护进程稳定后再放宽到 `sheng-autoreset=300` / `wd420/600` 观察 SpringBoard 与桌面交互.
- **优先参考已完成移植的 OS profile**: 遇到 iOS 27 用户态/AMFI/dyld/APFS/图形问题, 先对比 `../UniXNU/profiles/os/ipados-27.0.1-24A446/` 与 `macos-27.3-26C5035r/` 的补丁与配置, 复用上游已验证方案, 减少重复试错.


### 120 Hz 单层直出停帧

- 在新鲜 BootLog 中按连续槽核对 `[swap stats]`、`[latch timer]` 和队列头。屏幕静止时可以没有新 flip。队列一直有同一帧在途，且 flip、真实 latch 和退役计数都停滞，才是进度故障。
- `primary post/gate/reject` 依次统计主定时器到期、拿到 gate 和被拒绝的投递。对照当前截止时间、取消计数和首次复查记录来区分丢投递、等 gate、旧代次以及 CTL_FLUSH 仍待硬件处理。独立定时器用同一个 gate，无法替持锁者解除阻塞。
- `gop-latch-drop=7` 仅用于另打包的诊断轮，依次跳过第 54 次直出的初次 arm、第 55 次的主回调和第 267 次的细轮询重臂。通过条件是 `injected=7/7`、复查实读确认后退役，并继续翻帧。正常验收轮使用相同无注入镜像，保留两个各 320 秒的 120 Hz 连续抓包。

## 5. 致命异常与跨设备 ABI 快速排错

- **`___stack_chk_fail` / 不可归属 panic 精确调用点**:
  - `scripts/patch-xnu-entry-probe.py` 已在 `___stack_chk_fail+4` (保留 `pacibsp`) 自动安装 LR 捕获钩子 (tag `4`), 触发后在摄像头画面上显示 `0x4xxxxxxx` (即 `0xfffffff00xxxxxxx`), 直接在反汇编里定位触发指令.
  - 若 `peridot_grid.py` 因环境光拒绝自动解码, 直接读取 `full*.jpg` 高清帧并在绿色导轨内采样 8x4 网格灰度值, 可 100% 还原 32 位十六进制值.
- **检查跨设备 ABI JSON (J820AP vs D17AP)**:
  - iPadOS 27 (`J820AP`, `collection_slide=0x1f000000000`) 与 iOS 27 (`D17AP`, `collection_slide=0x0`, `kernelcache_sha256=d99b7719...`) 的 kext 地址完全不同. 所有原始 kext 绑定脚本 (`build-gop-legacy-display.py`, `build-adreno740-accelerator.py`) 必须核对 `kernelcache_sha256` 并检查 `kernel.json` 的 `native_original_branches` 中每个 `owner` kext 是否正确.
- **单 archive 修改 2 分钟极速增量重链**:
  - 修改 `build-adreno740-accelerator.py` 或单个板级 archive 时, 无需重跑全量 `unixnu build kernel`: 在 `unixnu.config.Context` 构造的相同 `linux_env + xnu_env + version_env` 下只重跑受影响的 archive 脚本, 删除 `mach.development.bcm2837.unstripped.noctf` 后调用 `bash scripts/build-xnu-4k-baseline.sh` 增量重链, 同步更新 pairing-pin (`native_sha256` + `reference_sha256`), 跑 Pass 2 `unixnu prelink` 与 `build-entry-probe.sh`, 实测端到端仅需 ~1 分 50 秒.
  - **注意**: 不要轻易改动 `osfmk/` 内核核心文件做临时插桩 (会移动上千个内核符号导致 pairing-pin 失配); 临时用户态异常/寄存器转储优先放在板级 archive (`package/BootProcessProbe.c` 的 `peridot_current_user_regs`), 编译 2 秒且仅需 `ld` 重链, 不会破坏 `osfmk` 偏移.

## 6. iOS 27 用户态 Metal 插件 (`NativeAdrenoMetalV2`) 与 PAC 排错

- **沙箱进程 `dlerror()` 零内核改动外带技巧**:
  - 在无串口/无控制台的沙箱守护进程 (`backboardd`) 中定位 `dlopen()` 失败原因时, 可用极简 dummy 插件调用 `dlopen()` 并将 `dlerror()` 拼成路径执行 `open("/private/var/root/DLERR_<msg>", O_CREAT|O_WRONLY, 0644)`. 沙箱拒绝日志 `Sandbox: backboardd deny(1) file-write-create ...` 会原样进入内核 `msgbuf.txt`, 无需改动内核即可拿到精确的 `dyld` 错误文本.
- **Linux `strip -x` 破坏 `LC_SYMTAB.stroff` 8 字节对齐**:
  - Kxbuild 的 `strip -x` 在 `nindirectsyms` 为奇数时会把 `LC_SYMTAB.stroff` 压到 4 字节对齐 (`stroff % 8 == 4`), iOS 27 `dyld` 会在 `F_ADDFILESIGS` 之前直接以 `mis-aligned LINKEDIT string pool` 拒载. 构建脚本中跳过 `strip -x`, 并在 `ldid` 签名前后断言 `stroff % 8 == 0 && symoff % 8 == 0`.
- **开源 `clang` arm64e `NSConstant*` 未签名 `isa` PAC 陷阱**:
  - 开源 `clang` 为编译期 ObjC 字面量 (`@0700` 等 `NSConstantIntegerNumber`) 生成未签名 `bind24`, 在 iOS 27 `objc_msgSend` (`autda x16, x10`) 处触发 PAC violation (`code=0x105`, `subcode=0xdac11950`).
  - 编译 `NativeAdrenoMetalV2.mm` 时必须加 `-fno-constant-nsnumber-literals -fno-constant-nsarray-literals -fno-constant-nsdictionary-literals`, 并在链接后用 `ipsw macho info --fixups` 断言 `NSConstant` 未签名条目数为 0.
- **DSC 崩溃地址快速符号化**:
  - 通过 `apfs-fuse-local` 挂载 `043-70208-711.dmg` 后 (注意 DSC 路径带 `root/` 前缀), 用 `ipsw dyld a2s` 定位符号, 用 `ipsw dyld extract` 提取对应 dylib 再用 `kxbuild` 的 `llvm-objdump -d` 反汇编.

## 7. iOS 27 Hello、触控与无网格验证

1. **检查最终 ADT。** `build-peridot-entry.py` 应合并整个 `adt`，只取 `adt.chosen` 会漏掉 `adt.defaults.u32`。从镜像提取 `kernel.macho.adt`，逐项确认 `vmm-present` 和 `sleep-disabled` 都是 32 位整数 1。三份归档镜像 `cb03916513`、`137a998af2`、`7646316351` 均通过此检查。
2. **核对可执行段边界。** 24A446 的 `__TEXT_EXEC` 从 `0xfffffff007310000` 重定位到 `0xfffffff00a17c000`，长度 `0xa20000`，按 4 KiB 对齐。触控与 HID 使用 `-Os` 控制体积。当前 51 条无名 `__TEXT,__cstring` 映射中，45 条在两端 NUL 边界完整匹配，其中 44 条在目标范围内唯一。另 6 条需逐项复查，重复字符串需结合上下文定位。
3. **按 D17AP ABI 生成 HID 声明。** 对照 `scripts/hid-device-24A446-d17ap.json`，核对虚表槽 181 的 `IOHIDDevice::handleReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits)`。保留枚举类型 `IOHIDReportType`，核对 PAC diversity `0xd548`。
4. **验证内核驱动匹配。** `HidInputProbe.cpp` 通过 `IOCatalogue::addDrivers` 注册内核 `IOHIDEventDriver` 的 SPI personality，匹配 `IOHIDInterface`、usage page 13、usage 4，绕过 DriverKit。用 `peridot-hid: IOHIDEventDriver matched touch service` 确认绑定。另查 `tp:c` 和 `hid:tx`，其中 `r=0` 表示提交成功，`e=3` 表示边沿钩子安装成功。该钩子也支持 `AppleUserHIDEventService`，需单独核对匹配日志。
5. **核对实际打包入口。** 先查 `payload.__file__`，避免旧 FAT16 helper 遮蔽核心脚本。确认 `--no-display-grid` 传到 `patch-xnu-entry-probe.py`，并在 `peridot-caller.S` 启用 `NO_DISPLAY_GRID`。检查 `show_grid` 保存状态后跳到 `park`，再以实机帧检查绿条和方格。

## 8. Pairing-Pin 自动重映射错绑地址：原因、修复与校验

### 原因

`helpers/pairing-pin/rebase-pairing-pin.py` 在把旧 pin rebase 到新 native 内核时，对 pin 独有 key（pin-only key）只做了一次“符号名 -> 地址”解析：

1. 用 `llvm-nm --defined-only`（实际调用 `llvm-nm -n`）按**符号名**查唯一地址；
2. 只把旧条目的 `entry.addend` 加到这个符号地址上；
3. 没有把旧 key 原本相对符号起点的**文件内偏移**带入新地址。

这对函数 key 通常成立，因为函数 key 基本等于符号起点；但 `restored-content` / `restored-refs` 条目记录的是字符串池、常量表、跳转表、对象/表项\*\*内部\*\*的精确地址。链接器只给这些表暴露一个符号起始地址，同一符号下的多个 key 在旧 pin 中各自指向 `符号起点 + 不同偏移`。脚本按符号名解析后，把这些 key 全部折叠到符号起点再加各自 addend，于是同一符号下的多个 key 被错绑到同一个（或偏移错误的）native 地址。

已经确认的 21 个错绑条目分布：

| 符号 | 错绑条目数 |
| --- | --- |
| `___doprnt.digits` | 5 |
| `_sysctl_bootobjectspath.kAsciiHexChars` | 4 |
| `__ZL21__CFPLDataEncodeTable` | 4 |
| `_kmem_ranges` | 3 |
| `_shot_at` | 3 |
| `_topology_info` | 1 |
| `__ZTV18IONVRAMCHRPHandler` | 1 |

示例：`__ZL21__CFPLDataEncodeTable` 的旧 key `0x70b0ed3/0x70b0f13/0x70b0f18` 被折叠到旧符号起点 `0x70b0e18 + addend`；修正后新 native 应分别为 `0x7170a62/0x7170aa2/0x7170aa7`。

### 正确处理办法

对 restored data 类 pin-only key，用“相对符号起点偏移”重建 native 地址：

```text
new_native = new_nm_symbol + (old_pin_native - old_nm_symbol)
```

其中 `old_nm_symbol` 必须来自**旧 native**（与旧 pin 同一次链接），`new_nm_symbol` 来自新 native，不能用新 native 直接加旧 addend。`out/_make_corrected_pin.py` 即按该公式修正了全部 21 项 restored data 条目，结果 pin 为 9543 functions / 794 data，SHA-256 `aeea16a6...`。

同时对 common key 保留 fresh matcher 结果，但增加完整性与碰撞校验：

- 校验符号名与映射地址匹配，不静默用 `addend` 折叠；
- 若多个不同 key 指向同一个 native 地址，且它们来自 restored 集合或位于同一数据符号内部，必须拒绝或走内容验证（在旧/新 native 中比对字节，而不是仅按符号名猜测）；
- 重跑 `ensure-pairing-pin.py` 与 `emit_prelink.py` 前，核对 `inputs.native_sha256` 和 `reference_sha256` 都同步更新，避免缓存旧 map 后回退到数百个 stub。

### 已排除的错误结论

修正 21 项错绑后重新 prelink 47f 内核，得到的 SHA-256 仍是 `47f49558...`，与修正前完全一致（0 unresolved、86 stubbed）。这说明这些 restored data 的 pin 折叠不是当时 47f 卡在 UEFI 菜单的根因；47f 的早期挂死应继续从补丁/内核入口差异定位。后续处理 pin 错绑仍需保留上述公式与碰撞校验，避免在其它构建中静默带入错误地址。

## 9. 内置 `PE_builtin_boot_args` 未生效：根因、修复与真机验证

- **现象**：`owner-staged-apps=1`、`owner-dataprotect=1`、`sheng-disable-jobs=com.apple.cameracaptured` 等常驻参数写在 `package/BootWatchdogPolicy.c` 的 `PE_builtin_boot_args[]` 中，但 iOS 27 XNU 的 `PE_parse_boot_argn()` / `PE_parse_boot_arg_str()` 只查询 `PE_boot_args()` 命令行，从不查询内建串；因此 staged system apps 不挂载、应用缺失，相关开关实际失效。
- **修复**：在 `pexpert/gen/bootargs.c` 增加弱定义 `PE_builtin_boot_args[] = ""`，并在 `PE_parse_boot_argn()` 与 `PE_parse_boot_arg_str()` 的命令行未命中时回退解析 `PE_builtin_boot_args`（补丁 `patches/xnu/peridot-builtin-boot-args.patch`）。链接时由 `BootWatchdogPolicy.c` 的强定义覆盖，命令行参数仍优先。
- **验证（2026-12-27，capture `20261227-151934-ea3d11fc36`，kernel native `53464a3b...` → prelinked `8c9577bd...`）**：
  - 使用 `--timer --watchdog-idle 240 --watchdog-max 270 --watchdog-grace 15 --sheng-autoreset 220 --kernel-arg cpumask=0xfd` 打包（镜像 `ea3d11fc...`，内核参数 996 字节）；
  - 持久 BootLog 新鲜写入：`[widget volume] /Applications view=2f000001:17 backing=1000008:18` 在 26.98s 出现，`/Applications` union 已带 `BINDM_SYSTEM_APPS`；`/Applications/MobileNotes.app/PlugIns/...`、`com.apple.mobileslideshow` 等 staged 应用被启动，SpringBoard pid=29 与 backboardd pid=49 在 81s 左右存活；
  - 设备在 `elapsed=245.31s` 自动返回 fastboot 并成功拉回 BootLog， 已验证 CPU1 看门狗与内核 sheng-autoreset 自动恢复链路有效，无需人工重启。
- **注意**：同一天的旧失败入口 `3cbccf1a...`（kernel native `a33d3b2c...`）在 UEFI 阶段挂死且从未写 BootLog；重建为 `8c9577bd...` 后早期启动正常。失败轮与成功轮的入口段布局/ADT/参数仅差 `task_wakeups_monitor_rate=0` 与 `log-power=1`，不是早期挂死的合理解释；更可能是旧轮 pairing-pin 修复前/修复过程中的映射或 prelink 产物缺陷。今后重建内核务必走 `ensure-pairing-pin.py` 并检查 `kernel.json` 的 `inputs.native_sha256`、`candidate_sha256` 与 `stubbed_modules`（基线 17）。

## 10. 无人值守轮次参数建议（含自动复位）

- **短诊断轮**（验证是否越过早期挂死）：`--timer --watchdog-idle 240 --watchdog-max 270 --watchdog-grace 15 --sheng-autoreset 220 --sheng-diag-export 180 --kernel-arg cpumask=0xfd`，约 4–5 分钟自动回到 fastboot/Android 并拉持久日志。
- **长桌面轮**（验证桌面/图标/壁纸）：`--timer --watchdog-idle 430 --watchdog-max 460 --watchdog-grace 15 --sheng-autoreset 415 --sheng-diag-export 350 --kernel-arg cpumask=0xfd`，约 7–8 分钟自动复位；即使内核在任意早期位置挂死，CPU1 计时器在 kernel entry 已启动，460s 绝对看门狗会兜底拉回。
- **8 核无看门狗轮**：仅在上面的 7 核 timer 轮已证明内核到达 SpringBoard 后再使用（`--panic-only`、无 `cpumask`，args 983 字节）；该轮若中途卡死无自动复位，需人工重启。
- **不要缩短 autoreset/export 间隔**：2026-12-28 探针轮把参数改成 `--sheng-diag-export 200 --sheng-autoreset 260` 后，200s 的 full-vfs 诊断导出改写 GPT 计数，`BootLog.c` 的 `h.gpt_last != h.gpt_open` 分支直接 `return`，跳过了 260s 的 autoreset，设备停在 Settings 无法自动回到 fastboot。已修复为“日志停止后仍等待并执行 sheng-autoreset”；在真机复验前，无人值守轮仍沿用已验证的 `415/350`（至少预留 60s 导出收尾），不要使用 260/200 这类紧缩组合。
- 所有 timer 轮必须在 `board.toml`/`--kernel-arg` 显式带 `cpumask=0xfd`；已删除废弃的自动 `smp-skip-cpu=1` 兜底，缺少 `cpumask=`/`cpus=` 时 builder 直接报错，避免生成从未启动逻辑 CPU 的无效镜像。
