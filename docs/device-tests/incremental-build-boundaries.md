# peridot 增量编译边界与高效调试路径（可持续更新）

本文保留 2026-12-24 起各轮测试的路径、版本和结果。以下 `/mnt/f/other_project/` 布局和辅助脚本对应当时的主机。当前 V57AP 的三仓布局和构建入口见[配套仓库说明](../upstreaming.md)，调试前先核对[调试手册](../debugging-playbook.md)。

## 1. 固定构建入口

- 构建树：WSL `/home/sypw/.cache/peridot27/port`（纯核心 UniXNU），设备仓库用 `-D /mnt/f/other_project/UniXNU-peridot` 传入。
- 不要运行 `scripts/build-peridot-wsl.sh` 的旧流程：它会把设备仓库覆盖进 port 根目录并用 `-D .`，破坏 format 2 的核心/设备分层（feeds.toml 被覆盖、ShengGmu.h 路径丢失都源于此）。
- 辅助脚本放在持久目录 `/home/sypw/.cache/peridot27/helpers/`，不要放 `/tmp`（WSL 重启后会被清空）。
  - `helpers/peridot-tree-kernel.sh`：`unixnu tree` + `unixnu kernel`。
  - `helpers/build-payload-diag.sh`：`unixnu payload`（需要 `--data-ramdisk .local-inputs/data/peridot-24A446.dbr`）。
  - `helpers/build-bootimg-diag.sh`：payload + `unixnu bootimg`。
- 所有命令都经 `unshare -Ur -m /home/sypw/.cache/peridot27/ns` 运行，命名空间内工具链路径显示为 `/opt/unixnu-linux`。

## 2. 实测耗时（无改动重复构建，tree + kernel）

| 场景 | 耗时 | 说明 |
| --- | --- | --- |
| 无改动，修复前第 1 次 | 120.6 s | reference 重链 + DEVELOPMENT 内核重编 kern_exec.o 并重链 |
| 无改动，修复前第 2 次 | 108.5 s | reference 复用（present），kern_exec.o 仍被重编 |
| 修复 owner 头文件 mtime 后第 1 次 | 109.8 s | 脚本自身变化导致 reference 增量重链一次 |
| 修复后第 2 次 | 102.5 s | reference 复用，kern_exec.o 不再重编，DEVELOPMENT 内核只重链 |

按阶段（以各阶段日志 mtime 估算，2026-12-24 02:26–02:27 一轮）：

| 阶段 | 约耗时 | 无改动时是否重新编译 |
| --- | --- | --- |
| `unixnu tree` + 预检 | ~2 s | 否 |
| 组件 component-*（8 个） | ~15 s | 基本复用；ShengUfs 约 10 s |
| archive-09/10 corecrypto-14（含 namespace） | ~34 s | **是**：1058/1058 个 .o 每次重编 |
| archive-16 adreno740-kits | ~14 s | **是**：46/47 个 .o 每次重编 |
| archive-19 sheng-source-storage | ~11 s | **是**：22/22 个 .o 每次重编 |
| archive-18 gop-legacy-display | ~6 s | **是**：10/10 个 .o 每次重编 |
| archive-20 peridot-touch | ~1–13 s | **是**：3/3 个 .o 每次重编并重建 .a |
| archive-21 power / 22 stubs | ~1 s | 复用 |
| archive-23 RELEASE reference | ~1 s（复用）/ ~9 s（脚本或输入变化后增量重链） | 由 source-state 判断 |
| DEVELOPMENT XNU（build-xnu-4k-baseline.sh） | ~5 s | 修复后只重链 |
| prelink（emit_prelink） | ~7 s | 每次重新生成 kernel.macho |

结论：当前“无改动”也要约 100 s，主要浪费在 corecrypto、adreno kits、source storage、legacy display、touch 这几个 archive 脚本每次全量重编。这是下一步优化的重点（给这些脚本加基于源文件/编译命令哈希的对象缓存）。

## 3. 修改什么会触发什么

| 修改内容 | 触发的重建 | 生效所需步骤 |
| --- | --- | --- |
| 设备 package/（板级 kit，如 BootLog.c、SourceStorage.cpp） | 对应 archive；reference 身份包含板级 archive 哈希，因此 reference 增量重链 | tree + kernel |
| drivers/、kits/ 下组件源码 | 对应 component/archive | tree + kernel |
| patches/xnu-12377/*.patch（XNU 补丁） | XNU 源变化；DEVELOPMENT 内核与 RELEASE reference 增量编译受影响文件 | tree（重新打补丁）+ kernel |
| configs/peridot_defconfig、board.toml 的 kernel 选项 | 传入环境变量变化；reference 身份包含 UNIXNU_/XNU_ 环境变量，变化会增量重编相关对象 | tree + kernel |
| scripts/build-fileset-release-reference.py | 脚本哈希计入 reference 身份 → reference 增量重链（约 9 s） | kernel |
| board.toml 的 payload/kernel_args、payload 大小 | 只影响 payload | payload（约 2 s） |
| board.toml 的 bootimg、FD、DTB | 只影响 bootimg | bootimg（约 2 s） |
| 工具链或编译器版本、模式变化 | reference 的 incremental-state 不兼容 → 清空并全量重建 reference（数分钟） | kernel |

注意：

- RELEASE reference 是对照内核，强制关闭 DEVELOPMENT 专用的 owner 开关（owner_cache_mount、owner_cache_startup、owner_boot_manifest、owner_data_mount、native_ram_block、owner_union_systemos、native_air_init、owner_cryptex_files、owner_cache_carrier*）。defconfig 打开这些开关只作用于 DEVELOPMENT 内核。
- reference 编译器身份已去掉 `InstalledDir:` 行，避免 `/home` 与 `/opt` 路径差异导致缓存失效。
- `build/xnu/owner-data-volume.h` 内容不变时不再重写，避免每次都重编 kern_exec.o。

## 4. 构建门禁

```bash
python3 scripts/peridot_build_gate.py <kernel.macho> <kernel.json>            # 严格：拒绝不可加载候选
python3 scripts/peridot_build_gate.py <kernel.macho> <kernel.json> --allow-unqualified   # 仅临时诊断镜像
```

## 5. 已知待办

- fileset 候选仍 loadable=false（missing 10、stubbed 243 / refs 439）；APFS vnodeop 已清零；需要按 metaclass/vtable 证据继续映射，禁止无 ADRP 证据的假映射。
- RELEASE reference / prelink 仍占无改动热测的主要剩余时间（对象 archive 已基本命中）。
- RELEASE reference / prelink 仍是无改动热测的主要剩余耗时。

## 2026-12-24 content-stamp caching (corecrypto / touch / Adreno kits)

Measured on WSL Ubuntu against the existing port tree (no source edits between runs). Helper scripts live under `/home/sypw/.cache/peridot27/helpers/` (not `/tmp`).

### Before (prior session, no-change `unixnu tree` + `unixnu kernel`)

- Wall time about **100 s**.
- `build-corecrypto-14.py` recompiled all **1058** objects across plain + namespaced variants (~34 s dominant).
- `build-adreno740-kits.py`, `build-gop-legacy-display.py`, `build-sheng-source-storage.py`, and `build-peridot-touch.py` also rebuilt objects every time.

### After (this session)

Content identity for each object = SHA-256(source bytes || compile command || relative path). A `.stamp` next to the `.o` records that identity. Archives are reused when every object is cached and the object-name manifest matches.

| Run | `unixnu kernel` wall | plain corecrypto | namespaced corecrypto | candidate sha256 |
| --- | --- | --- | --- | --- |
| complete (first full after fix) | **92 s** | 529/529 cached | 0/529 cached (first ns fill) | `beb9d55d…` unchanged |
| warm (immediate re-run) | **59 s** | 529/529 cached | 529/529 cached | `beb9d55d…` unchanged |

Scripts updated (sources of truth + synced into the port tree):

- `../UniXNU/scripts/build-corecrypto-14.py`
- `scripts/build-peridot-touch.py`
- `scripts/build-adreno740-kits.py`

Still rebuild-heavy on a no-change kernel pass: `build-gop-legacy-display.py`, `build-sheng-source-storage.py`, several `build-arm-driver.py` components, and the RELEASE fileset reference / prelink steps. Those are the next stamp targets if wall time must drop further.

### Boundary reminder

| Change | Rebuilds |
| --- | --- |
| corecrypto `.c` only | that object + both archives if namespaced depends on plain |
| peridot touch / GeniSpi / TouchProbe | `libPeridotTouch.a` only when stamp misses |
| Adreno kit `.c`/`.cpp` | matching kit object + `libAdreno740.a` |
| XnuPrelink matcher / reviewed fixtures | fileset map + `kernel.macho` (archives unchanged) |
| nothing | warm `unixnu kernel` ~59 s today (was ~100 s with tree) |

## 2026-12-24 class-pointer mappings + remaining archive stamps

### Reviewed mappings added to `kits/XnuPrelink/fixtures/fileset-d17ap-24A446-symbols.json`

| original | native_symbol | evidence summary |
| --- | --- | --- |
| `0xfffffff00ad75af0` | `__ZN7OSArray10gMetaClassE` | `OSArray::getMetaClass` ADRP/ADD at `0xfffffff00a8759b0`; map names site by vtable |
| `0xfffffff007c61550` | `__ZN7OSArray9metaClassE` | chained fixup rebases to OSArray gMetaClass; 11 kext clients match v57ap fixture |
| `0xfffffff00ad75dd8` | `__ZN8OSSymbol10gMetaClassE` | `OSSymbol::getMetaClass` ADRP/ADD at `0xfffffff00a8aeb14` |
| `0xfffffff007c61558` | `__ZN8OSSymbol9metaClassE` | chained fixup rebases to OSSymbol gMetaClass; 5 kext clients |

Rejected: map.json `reference-data` label of `0xad75af0` as `OSObject::gMetaClass` (ADRP proves OSObject gMetaClass is `0xad786b8`).

### Fileset counts

| metric | before | after |
| --- | --- | --- |
| candidate sha256 | `beb9d55d…` | `784c4890…` after fixture+adreno-archive repair; warm no-change then held |
| loadable | false | false |
| closure_pointers_unmapped | 235 | 215 |
| missing targets | 73 | 69 |
| stubbed targets / refs | 243 / 439 | 243 / 439 |
| APFS missing targets | 55 | 55 (all in `__DATA`, file bytes zero / BSS-like; need getMetaClass/vtable IDs) |

### Archive content-stamp expansion

Also stamped: `build-gop-legacy-display.py`, `build-sheng-source-storage.py` (plus flag_key so component vs `--peridot-firmware-ufs` do not clobber), `build-arm-driver.py`.
`build-adreno740-kits.py` now `unlink`s `libAdreno740.a` before `ar` so warm rebuilds do not keep prior accelerator members and duplicate them via libtool merge.

| Run | `unixnu kernel` wall | notes |
| --- | --- | --- |
| after mappings (first) | **117.6 s** | stamps filling for new builders |
| failed warm (adreno dups) | 54.7 s then link fail | fixed by kits unlink |
| clean rebuild after adreno fix | **113.5 s** | kits archive rebuilt |
| true warm no-change | **25.1 s** | gop 6/6, sheng 19/19, corecrypto 529/529, arm-driver reuse; sha held `784c4890…` |

Still rebuild-heavy relative to object stamps: ShengUfs/archive-19 until flag_key stamps are warm, RELEASE reference, prelink.

## 2026-12-24 vnop_*_desc APFS closure (host-only)

- Evidence: each of 55 APFS-reported missing kernel `__DATA` slots is a `vnodeop_desc` object whose chained fixup at +0x8 targets the operation name C string (`default` / `vnop_*`). Anchors `_vnop_default_desc` and `_vnop_mkdir_desc` validate the same field. Native `llvm-nm` defines the matching `_vnop_*_desc` symbols.
- Added 55 reviewed `data` entries to `kits/XnuPrelink/fixtures/fileset-d17ap-24A446-symbols.json` (device + port cache copies). Backups under `~/.cache/peridot27/helpers/backups/`.
- Rebuild: `unixnu kernel` exit 0 in 81.11 s (fixture change; not a no-op warm).
- Counts before → after: missing targets 69 → 14 (APFS 55 → 0); `closure_pointers_unmapped` 215 → 29; stubbed modules/targets/refs still 27 / 243 / 439.
- Candidate sha256: `263728535559f65039a7ba0157dcb5cadb6f8c4e5aa1d0da376b942c17554331`.
- `mapping_complete` still false (14 non-APFS missing remain). `loadable` remains false: `fileset_emit.py` hardcodes `loadable: False`; `mapping_complete = not bool(emit.missing)` only. Stubbed refs do not block `mapping_complete`.
- Remaining missing (14 unique): IOKit/platform BSS and a few `__DATA_CONST` slots near `IOMapper` / `OSSet::metaClassE` — need getMetaClass ADRP/string evidence before mapping.
- Helper scripts stayed in `~/.cache/peridot27/helpers/` (scratch/backups) and `C:\Users\wumxi\unixnu-peridot-helpers\`; nothing of ours in `/tmp`.
- Recorded: 2026-12-24 03:34 Asia/Shanghai

- Diagnostic image rebuilt host-only: `peridot-ios27-diag-newfd.img` sha256 `84e65aa5099dca3e65fa566b5a23f9d1738242f82a37d23b927b49c7766bd4c6`; payload embeds kernel `263728535559f65039a7ba0157dcb5cadb6f8c4e5aa1d0da376b942c17554331`; embedded firmware DTB FDT totalsize 710660.
- Warm no-change `unixnu kernel` after mappings: 28.90 s, sha unchanged. RELEASE reference and prelink still rerun every build (no input-unchanged skip found in this pass).


## 2026-12-24 IOKit/platform missing closure (host-only)

- Added 4 reviewed `data` entries to `kits/XnuPrelink/fixtures/fileset-d17ap-24A446-symbols.json` (device + port cache):
  - `__ZN6IOPMGR10gMetaClassE` @ `0xfffffff00ad76d20` — IOPMGR getMetaClass ADRP/ADD/RET at `0xfffffff00a935968`.
  - `__ZN8IOMapper9metaClassE` @ `0xfffffff007c26458` — `__ZTV8IOMapper` mapped at +0x10; native metaClassE/superClassE/ZTV stride 0x8/0x10.
  - `__ZN5OSSet10superClassE` @ `0xfffffff007c2fca8` — +0x8 from mapped OSSet::metaClassE; did **not** map +0x10 as ZTV (`__ZTV5OSSet` already at `0xfffffff007c1ea50`).
  - `__ZN21IOInterruptController10gMetaClassE` @ `0xfffffff00ad77430` — getMetaClass ADRP/ADD/RET; both IOCPUInterruptController and IOSharedInterruptController MetaClass ctors pass this address as superclass; nm-adjusted native sits +0x28 after mapped IODMAController::gMetaClass.
- Rebuilds: `unixnu kernel` exit 0 (~81–83 s with fixture change). Warm path unchanged otherwise.
- Counts before (post-vnop) → after: missing targets **14 → 10**; modules **7 → 6**; `closure_pointers_unmapped` **29 → 23**; stubbed still **27 / 243 / 439**.
- Candidate sha256: `f32205e3e0342096d3ee55afb8532970782cb378e39dcf21d11d2a62e615ea08`.
- `mapping_complete` still false. `loadable` / `runtime_qualified` remain **false** and are still hardcoded i- `fileset_emit.py` (~line 753); the build gate never invents true values — `qualified` requires loadable ∧ runtime_qualified ∧ mapping_complete ∧ zero stubbed refs ∧ not allow_missing. No gate/loadable code changed.
- Remaining 10 missing (unique): `0xfffffff007c2fcb0, 0xfffffff00ad76dc8, 0xfffffff00ad76f30, 0xfffffff00ad770a8, 0xfffffff00ad77190, 0xfffffff00ad77248, 0xfffffff00ad77270, 0xfffffff00ad78268, 0xfffffff00ad784f8, 0xfffffff00ad78520`. Still need getMetaClass ADRP / class-name / fixup evidence; `0xfffffff007c2fcb0` left unmapped because contiguous ZTV view conflicts with existing `__ZTV5OSSet` mapping.
- `loadable` meaning (report only): emit always writes False; `mapping_complete = not bool(emit.missing)`; stubs do not clear mapping_complete; `runtime_qualified` also hardcoded False until a future qualification step exists. Gate `allow_unqualified` only permits experimental diagnostic packaging without rewriting those fields.
- Stubbed 243 targets: kext TEXT addresses rebound to `_unixnu_fileset_unmapped`; **none** currently named in `kernel.map.json` functions/data. Top consumers include nearly every selected kext for `0xfffffff00a871144` (26 refs). No evidence-based un-stubbing in this pass.
- Diagnostic image `peridot-ios27-diag-newfd.img` still embeds older kernel `26372853…` (sha `84e65aa5…`); not rebuilt this pass; not device-tested. Temporary boot expectations unchanged: UEFI/UniXNU menu can appear before fileset load (`loadable=false` does not block the menu); prepare persistent BootLog first, camera fallback, ~180 s observation. Do not flash/reboot from this pass.
- Helper scripts stayed in `~/.cache/peridot27/helpers/` and `C:\Users\wumxi\unixnu-peridot-helpers\`; `/tmp` has no peridot/unixnu leftovers.
- Recorded: 2026-12-24 04:05 Asia/Shanghai

## 2026-12-24 layout-only review + remaining gMetaClass closure (host-only)

- Layout-only entry `0xfffffff007c26458` -> `__ZN8IOMapper9metaClassE`: **confirmed** by independent fixup evidence and kept. The chained fixup stored in the slot targets `0xfffffff00ad76f30`; the IOMapper MetaClass initializer at `0xfffffff00a947d8c` constructs that object with class-name string `IOMapper` and superclass `IOService::gMetaClass`, so it is `IOMapper::gMetaClass`. The next slot `0xfffffff007c26460` holds `IOService::gMetaClass` (superClass). The AppleARMPlatform pointer table at `0xfffffff007ce12d0` lists the slot among other `*::metaClassE` pointers. Evidence text appended in the fixture. No ADRP reference to the slot itself.
- Layout-only entry `0xfffffff007c2fca8` -> `__ZN5OSSet10superClassE`: **contradicted** and reverted. The slot's chained fixup targets `0xfffffff00ad77020`, which `__ZNK11IOMemoryMap12getMetaClassEv` (`0xfffffff00a94d57c`) returns. `OSSet::superClassE` would point at `OSCollection::gMetaClass` `0xfffffff00ad75db0`: the OSSet MetaClass initializer at `0xfffffff00a8aca7c` passes `'OSSet'` with superclass `0xfffffff00ad75db0`, and the OSCollection initializer at `0xfffffff00a877824` constructs `0xfffffff00ad75db0` with name `'OSCollection'`. (Map label of `0xfffffff00ad75db0` is `__ZN8OSString10gMetaClassE`, duplicated with `0xfffffff00ad75e00`; pre-existing, not changed here.) The slot is instead reviewed as `__ZN11IOMemoryMap9metaClassE` (points at its own class gMetaClass). Backup before change: `~/.cache/peridot27/helpers/backups/fileset-d17ap-24A446-symbols.json.20261224-041658.before-osset-revert.bak`.
- Added reviewed `data` entries (device + port cache), each backed by MetaClass initializer this/class-name/superclass arguments, getMetaClass ADRP/ADD/RET, and/or the `metaClassE` slot chained fixup:
  - `0xfffffff007c2fca8` `__ZN11IOMemoryMap9metaClassE` (replaces the reverted OSSet::superClassE row)
  - `0xfffffff007c2fcb0` `__ZN11OSSerialize9metaClassE` (fixup -> `0xfffffff00ad75d38` = OSSerialize::gMetaClass via getMetaClass `0xfffffff00a8aa050` and initializer `'OSSerialize'`)
  - `0xfffffff00ad76dc8` `__ZN13IOCommandGate10gMetaClassE`
  - `0xfffffff00ad76f30` `__ZN8IOMapper10gMetaClassE`
  - `0xfffffff00ad770a8` `__ZN21IOSubMemoryDescriptor10gMetaClassE`
  - `0xfffffff00ad77190` `__ZN18IODTPlatformExpert10gMetaClassE`
  - `0xfffffff00ad77248` `__ZN12IOPlatformIO10gMetaClassE`
  - `0xfffffff00ad77270` `__ZN5IOCPU10gMetaClassE`
  - `0xfffffff00ad78268` `__ZN24IOProviderPropertyMerger10gMetaClassE`
  - `0xfffffff00ad784f8` `__ZN24IOBufferMemoryDescriptor10gMetaClassE`
  - `0xfffffff00ad78520` `__ZN17IONVRAMController10gMetaClassE`
- Rebuild: `unixnu kernel` exit 0, 81.31 s. Candidate sha256 `48d057972408f32f126ddad1ee604ed1f463cdc923e4c0cb22ee716ec2e371e6`.
- Counts before -> after: missing targets **10 -> 0** (modules 6 -> 0); `closure_pointers_unmapped` **23 -> 0** (key no longer emitted); `mapping_complete` **false -> true**; stubbed **27 modules / 242 targets / 438 refs** (was 27 / 243 / 439).
- `loadable` and `runtime_qualified` remain **false** (hardcoded in `fileset_emit.py`); gate unchanged. `mapping_complete=true` only means no missing closure targets; stubbed refs remain.
- Diagnostic image not repacked; `peridot-ios27-diag-newfd.img` still embeds older kernel `26372853...`. No device access.
- Helper scripts stayed in `~/.cache/peridot27/helpers/` and `C:/Users/wumxi/unixnu-peridot-helpers/`; `/tmp` has no peridot/unixnu leftovers.
- Recorded: 2026-12-24 04:25 Asia/Shanghai


## 2026-12-24 pairing pin survives normal kernel rebuild

Last update: 2026-12-24 11:10 (UTC+8).

Problem: restored fileset pairings (9541 functions / 799 data, matcher 11) lived only in a
manual pin. A normal `unixnu kernel` rematch rewrote `kernel.map.json` to ~8520/589 and
stubbed ApplePMGR again (27 modules). Aligned candidate `23a10ea3` needs the restored map.

Fix (do not swap in an old kernel binary):

1. Pin directory: `/home/sypw/.cache/peridot27/helpers/pairing-pin/`
   - `aligned-kernel.map.json` sha256 `a1b2035e742acf1adc525019b4075469afaf09e4e02577053125e4b35cdaf6de`
   - `ensure-pairing-pin.py` installs the pin into the work map when native+kernelcache
     hashes still match the pin inputs; refuses a stale pin unless `--allow-mismatch`.
2. Device copy: `scripts/ensure-pairing-pin.py`
3. Automatic hooks:
   - `helpers/peridot-tree-kernel.sh` runs ensure before `unixnu kernel`
   - `scripts/build-peridot-wsl.sh` runs ensure when `PERIDOT_DRIVER_FILESET=1`
   - `scripts/unixnu/kernel.py` `prelink()` runs ensure with the real native/kc paths
     immediately before map reuse / emit_prelink (survives native rebuild ordering)

Verification (this session): planted a degraded 8520/589 map, ran `unixnu kernel` only.

| metric | before ensure | after rebuild |
| --- | --- | --- |
| work map functions/data | 8520 / 589 | 9541 / 799 |
| `kernel.macho` sha256 | `9485a359…` | `23a10ea3…` (aligned) |
| stubbed modules | (ordinary) | **17** |
| ApplePMGR stubbed | yes on ordinary | **no** |
| wall time | | ~44 s warm |

If native sha changes, the pin inputs no longer match: ensure leaves the map alone
(`--allow-mismatch` in the prelink hook) and prelink rematches. Re-derive pairings for
the new native; do not force-install a stale map.


## 2026-12-24 timeout=3 temporary boot: menu reached, countdown frozen

Capture: `out/captures/20261224-110404-5bc0d8a756-timeout3-aligned/`
Image sha256 `5bc0d8a7563e970d98409978e67dd0dbd8deb3bd60e65ec490eba42cfdcb418a`
(kernel artifact `23a10ea3…`, timeout=3). Temporary `fastboot boot` only; nothing flashed.

Observed on camera (180 s host window):

| frame | screen |
| --- | --- |
| full0 | OEM FASTBOOT |
| full3 | black |
| full10 | Apple-style connect/restore glyph |
| full30–full179 | UniXNU menu (smiley, Chinese “白屏重启”, entry tiles) — stayed here |

Result: menu appeared, but the default kernel entry was never entered. Device did not
return to Android before the host deadline; later `sheng-autoreset` brought Android
back. No checkerboard/progress-grid attributed to XNU; BootLog after return not used
as primary evidence for this attempt.

Cause: `package/UniXNUPkg/Library/UniXNULib/Menu.c` cancels the countdown on the
**first** `ReadKeyStroke` success. peridot’s input path can report phantom keys
(`build-peridot-entry.py` already documents this). With timeout=3 those phantoms
freeze the menu at “Select an entry”.

Fix in progress (host sources patched this session):

- Drain queued keystrokes before the menu loop starts.
- Ignore unrecognized scan/unicode values during countdown; only Up/Down/Home/End/
  Enter/Space/digits/Esc cancel the timer.
- Sources: `UniXNU/package/.../Menu.c` and the port tree copy. Rebuilding the
  payload `UniXNU.efi` / boot image is required before the next temporary boot can
  validate the fix. Keep timeout=3.

## 2026-12-24 摄像头曝光：引导界面要用手动曝光 -3

- 内置摄像头（1280x720）默认自动曝光会把亮屏拍成过曝白块，无法判读。手动曝光其实可用：OpenCV `CAP_PROP_AUTO_EXPOSURE=0.25` + `CAP_PROP_EXPOSURE=-3`（此前“手动曝光全黑”的结论是误判，已复测推翻）。不要去改手机 `screen_brightness`：对 bootloader/内核阶段无效，已还原并把 `svc power stayon` 关掉。
- 采集时用环境变量 `PERIDOT_CAMERA_EXPOSURE=-3`（`scripts/peridot-gridcam-hd.py` 已支持，会写入 camera.json 的 exposure）。FASTBOOT 屏和引导菜单均清晰可读。
- 验证捕获：`out/captures/20261224-142530-ebfef15b29-root-trust-manexpo/`（同一 root-trust 镜像 ebfef15b29 临时 `fastboot boot`，无刷写）。
  - full0–10 OEM FASTBOOT；full11–13 **UniXNU 引导菜单**（logo + version 0.1.0，菜单项 `1 peridot unmappedPanic…`、`2 Restart`、`3 Power off`，底部 Booting… 行可读）；full14–201 是彩条+白块的画面（不是内核 verbose 文本，之前是过曝误读）；full202–235 黑屏；full236 起回 Android，elapsed 237.7 s（与上次一致）。

## 2026-12-24 root-trust 1 s panic 根因：pairing map 的 native 地址整体滞后（已修，进入 iOS 用户态）

**结论**：`kernel.map.json`（pairing pin 重基产物）里 5085/9541 条函数配对的 `native`
地址已与当前 native 内核脱节（3001 条 −0x20、2077 条 −0x18、7 条重名条目也错），
地址甚至不是 native 的 function start。emitted collection 用这张表把 corecrypto
`__auth_stubs` 的 GOT slot 指到 `_panic_init+0xb8`（0xab5de4c）而不是 `_panic`
入口（0xab5de6c），于是 root-trust 构建在引导菜单后 ~1 s 必 panic。

**怎么发现的**（静态对照，未上机）：

- corecrypto 36 条 auth stub → GOT slot → 目标：只有 panic 那条落在 `_panic_init`
  体内的 0xab5de4c（`_panic` 前 0x20），其他 stub 也普遍落在“符号前 0x20/0x18”。
- 原版 Apple kernelcache 同 slot raw = `0x8011000003a244f8` → `0xfffffff00aa284f8`
  （pacibsp 函数入口）；我们 emitted collection 同 slot → 0xab5de4c（错）。
- 用 kit `Side.name_at(0x7cb5e4c)` 返回 `('_panic_init', 0xb8)`，`_panic` 真符号在
  0x7cb5e6c；`kernel.map.json` 却记 `_panic → 0x7cb5e4c`。
- 统计：pin map 的 9541 条里只有 4659 条 native 地址在 `function_starts` 里；
  按 `name`(+`addend`) 在 `llvm-nm` 里重解析：9525 条唯一命中且都在 starts。
- 机制：`rebase-pairing-pin.py` 对 common key 取 “fresh” 的 native，而 `unixnu.kernel`
  prelink 先跑 `ensure-pairing-pin.py` 把 pin 覆盖成 work map → “fresh” 就是 pin 自己，
  重基等于把旧地址抄回自己，native 重编后地址漂移永远修不回来。

**修法**：`scripts/repair-pairing-map.py`（自带备份，写到 pin + work + helper + 2 个
artifact 副本）：

```bash
cd /mnt/f/other_project/UniXNU-peridot
python3 scripts/repair-pairing-map.py            # dry-run
python3 scripts/repair-pairing-map.py --apply    # 写回 5 处副本
```

- 每条形如 `new = nm(name) + addend`，必须落在 `function_starts`；重名 16 条按
  同形 digest（`_panic_trapping_policy::trap` 克隆）→ 函数尺寸 → 与旧地址最近且
  位移为 +0x18/+0x20 的顺序消歧，全部可判定。
- 修复结果：9541 条全部落在 native function start（4456 条原样、5085 条修正）。
- 旧 pin 备份：`helpers/pairing-pin/aligned-kernel.map.json.bak-797d7eb18375-stale`。

**重编与验证**（踩坑：`build-entry-pacfix.sh` 只打包现成的 kernel.macho，**不重跑
prelink**；`unixnu kernel` 的设备仓库参数要是 `-D /mnt/f/other_project/UniXNU-peridot`，
`-D .` 会报 `feeds.toml needs a source with kind = "soc"`）：

1. `rerun-prelink.sh`（等价于 `unixnu kernel -D /mnt/f/other_project/UniXNU-peridot`，环境同
   `measure-incr.sh`）→ 新 kernel.macho `77a7170a…`。
2. 校验 GOT slot：`0x80f6620` raw → `0xfffffff00ab5de6c`（`_panic` 入口）；
   `0x80f65a0` → `0xfffffff00ab71924`（`___stack_chk_fail`）。
3. `build-entry-pacfix.sh` → img `b8d2ad83…`（source_sha256 77a7170a…）。
4. `prep-pacfix-capture.py repair-map` + `launch-current-capture.ps1`
   （`PERIDOT_CAMERA_EXPOSURE=-3`）。

**实测结果**（capture `out/captures/20261224-204456-b8d2ad83fd-repair-map/`，临时
`fastboot boot`，未刷任何分区）：

- 1 s panic 消失；屏幕停在 caller grid 页（无 panic 画面），full88–137 稳定显示。
- `persistent-report.txt`：`boot_outcome=acknowledged`，`primary_source=persistent-log`
  验证通过；launchd 走到 `Early boot complete. Continuing system boot.`（t≈105 s），
  SpringBoard pid=29 / backboardd pid=65 / launchd pid=1 均在 mach_msg2_trap 睡眠，
  amfid、keybagd、lockdownd、backboardd 等几十个守护进程已由 launchd 拉起。
- t≈120 s 是测试自身的 `sheng-autoreset=120` 定时回 Android（非内核崩溃）；
  Android 回来后 `boot_outcome=acknowledged`，`camera_frames=144 grid_frames=431`。
- 下一步：桌面/显示栈（屏幕还停在 caller grid，未切到 SpringBoard UI）。

## 2026-12-24 NativeMetal V2 GPU addon：已打包，待真机验证

**结论**：`sync=0` 采集 `20261224-230510-0f000189c2-sync0-300` 已越过此前约
137 s 的 BootLog writer 停滞：writer 到 `round=128 / uptime_s=255`，内核时间到
`282.467579s` 时因 `watchdogd[162]` 退出触发 panic。两次 `sync=1` 采集仍在
137–138 s 停止，但同一新内核的 `sync=1` 对照尚未完成，暂不把因果关系写成完全闭环。

该轮 `backboardd` 在 `request_power_change` 后两次异常退出；存活 `backboardd`
主线程停在 `CAWindowServer _detectDisplays` → `AppleDisplay::new_server` →
`AccelServer::renderer` → `CAMetalContextCreate` → `CAMetalContextCreate_block_invoke`。
`[display state]` 仍全零、`prepare calls=0`，屏幕全程停在 caller grid。当前主阻塞点
已从 IOMFB 注册转向 Metal 前端加载。

**NativeMetal 构建与打包**（Linux WSL，使用本机 Kxbuild iPhoneOS 27.2 SDK）：

- 源码：`Allenwdk/NativeMetal` `feat/a735-bringup`，commit
  `d3eaca6c8faf0c87b8176e7aae148ea77a66ee7d`；Mesa pin
  `85fda3b36405bcaea8bffc64aa4f2651dc90770d` / tree
  `b72ff1eb2138026ed6aba524770899faabf7d7c8`。
- 构建入口：`scripts/build-native-metal-ios27.py`（Uke `uke-clean-20261202`
  分支副本），Rust `1.98.0` + `rust-src`，`arm64e-apple-ios27.0`，输出
  `NativeAdrenoMetalV2.bundle` 与 `NativeAdrenoShaderCacheWorker`。
- Kxbuild SDK 缺少私有 `IOGPU.framework` 的链接期 stub；补最小
  `IOGPU.tbd`（仅 `IOGPUMetalDevice` 类符号）后链接通过。Kxbuild `codesign`
  许可证过期，改用 Procursus `ldid` Linux 版做 4 KiB adhoc 签名；bundle 先
  递归签名生成 `CodeResources`，再单独重签主可执行文件以保留 `CS_ADHOC`。
- 签名结果：插件 CDHash `41d29180e23829e05e9e51d7cff8ff174278cb6a`，worker
  CDHash `a4a243706d7deff80bad4db2fbdb047143c20000`。
- 打包脚本：`scripts/pack-native-metal-addon.py`。生成
  `gpuaddon.bin`（6 个条目，2,643,032 字节，SHA-256
  `6069692a27a340b5b80e765e7e4a6367793497934b2956076b7130c9b2f1ba4d`）与
  `owner-trust.bundle`（保留两份 D17AP 官方模块字节不变，再追加 owner 模块；
  SHA-256 `05ab3870b8f2f2d5270cddc3294f08a284608038ea36dc3e205abc1436390889`）。
- `board.toml` 增加 `log-gpu=1`，使 `GpuPowerProbe` 输出 addon 文件数、挂载阶段
  和 Metal 发布标记。`build-peridot-entry.py` 在带 `--gpu-addon` 时把 payload
  从 92 MiB 增到 96 MiB，并记录 `gpu_addon_sha256`、`gpu_addon_entries`、
  `owner_trust_cache_sha256` 和 `owner_trust_modules=3`。

**本地镜像**：

- `out/artifacts/driver-fileset/unmappedPanic-3s-timer-wd420-600-8-trust-ufs-root-data-gpu-metal-wd420/peridot-xnu-entry-ram-only.img`
- SHA-256 `14312b3bc1190a7dc6756b2dc92ec0e85782c01fb74f54fda96ef93646a1e628`，
  102,928,384 字节；payload SHA-256
  `39a6042a23f9d1fe98e2d01d5d897581828498976dd82e4ae9cf9aa3a1658d11`。
- `peridot-timed-test.py --archive-only` 已通过 metadata、image SHA、owner trust
  和 kernel argument 校验；本轮没有连接设备，未执行 `fastboot boot`。

**设备回来后的验证顺序**：

1. 先确认 Android 或 bootloader fastboot 枚举，再用 `scripts/peridot-timed-test.py`
   的严格 live-session 探针临时启动该镜像；禁止 `fastboot flash`。
2. 在 BootLog 搜索 `A files=`（应大于 0）、`UKE GPU ADDON`、`M`/`K` 发布行、
   `NativeAdrenoMetalV2.bundle` 访问和 backboardd 是否还进入
   `CAMetalContextCreate` 崩溃循环。
3. 若 `A files=-1`，先查 payload/addon 是否真正写入；若 `A files>0` 但插件未加载，
   查 bundle 名、`NSPrincipalClass=NativeAdrenoMetalV2Device`、CDHash 与 AMFI；
   若插件加载但仍无 UI，再回到 WindowServer/显示扫描链。

## 2026-12-25 GPU 探针调用点修复：已实际运行，停在 GMU context Allocate

**结论**：`sheng_gpu_power_probe()` 之前没有任何调用点，GPU 探针虽然被打包进内核，
但从未执行。现在 `native_legacy_display_late_probe()` 通过
`__attribute__((weak_import))` 调用它，构建门禁把 `_sheng_gpu_power_probe` 列入
`REQUIRED_STRONG_BOARD_SYMBOLS`。静态检查确认 `LegacyDisplayProbe.o` 保留未定义
符号 `_sheng_gpu_power_probe`，reference kernel 中出现实际
`bl ... <_sheng_gpu_power_probe>` 调用。

**真机结果**（capture `out/captures/20261225-010704-2bc84085d9/`，临时
`fastboot boot`，未写入任何分区）：

- 镜像 `out/artifacts/driver-fileset/unmappedPanic-3s-timer-wd420-600-8-trust-ufs-root-data-gpu-metal-wd420/peridot-xnu-entry-ram-only.img`，
  102,928,384 字节，SHA-256
  `2bc84085d948cf7edc938b9cf7508497ed797dffb95190d3a070d9b87bcfefcb`；
  kernel `source_sha256` 为
  `1cbef52c0ef407429234a80d3daa5fc76860b81c73fb03e2045320bab187d23d`。
- fresh `OKAYperidot` 探针通过后临时启动；持久 BootLog 归属通过，主证据位于
  `persistent/untagged-1b7cdafd/msgbuf.txt` 与 `slots.txt`。
- GPU addon 成功挂载：`A files=6 wr=6 same=0 fail=0 err=0 mount=5/0`。
- GPU 探针确实运行：`X4 GPU m9 gcc=ok cc=ok sm=ok gp=skip io=0 pw11`，但随后停在
  `X5 GMUCTX step 1 running`，未到达 GMU 前置、冷启动、`publishMetal()` 或
  `IOAcceleratorES` 发布。
- `[display state]` 仍全零，`prepare calls=0`；`backboardd` 仍四次因
  `EXC_ARM_DA_ALIGN` 退出（169.188s pid 65、212.881s pid 148、268.995s pid 172、
  303.074s pid 201），最终仍在 vImage 对齐异常路径。

**下一步**：`GMUCTX step 1` 对应 `NativeAdrenoGmuContext::Allocate`。该步骤调用
`NativeAdrenoGmuAllocator::allocate()`，把 `0xffc000` 字节的 GMU icache 以
`kIOMemoryPhysicallyContiguous` 方式申请；在碎片化的设备内存上，这个物理连续
申请会在到达 SMMU 映射前阻塞。GMU 已有自己的 SMMU context，payload 不需要物理
连续。下一步改为分散物理页，并把每个 descriptor 映射成 write-combined 的内核
CPU 视图，然后继续验证 GMU context、SMMU、冷启动和 Metal 发布链。

## 2026-12-25 GMU context Allocate 修复：进入时钟与启动配置构建

**修法**：`NativeAdrenoGmuAllocator::allocate()` 不再给五个 payload 加
`kIOMemoryPhysicallyContiguous`，改为普通分散页；`NativeAdrenoGmuContextPayloads()`
返回每个 payload 的 `IOBufferMemoryDescriptor`，由 `GpuPowerProbe::gmuColdStart()`
用 `kIOMapWriteCombineCache` 建立 CPU 视图。GMU 通过自己的 SMMU context 把这些页
映射到固定 IOVA。host 测试 `test_gmumem`、`test_gmumap`、`test_gmuctx` 均通过，
其中 `test_gmumem`/`test_gmuctx` 增加了 `ScatterUnlessContiguous` 场景，确认
`0xffc000` 字节 icache 在禁止物理连续申请时仍能分配并完成 context。

**真机结果**（capture `out/captures/20261225-013800-f4adf215f6/`，临时
`fastboot boot`，未写入任何分区）：

- 镜像 SHA-256
  `f4adf215f644660e8ba2e6a5af0bfe1ff9056460ad761dbdc39b096e7c95ccd2`；
  kernel `source_sha256`
  `20b45a9048dcd40fde62fedcdb6f62f32c408a4f32ff95417eba0a7eb771c83f`。
- 持久 BootLog 归属通过；`A files=6 wr=6 same=0 fail=0 err=0 mount=5/0`。
- `X4 GPU m9 io=0 pw11 G1/0/0/0`，`X5 C s7 f0 l3 u2/1 pe0000005 o1 h505 g303`，
  `X6 pe0000005 o1 l44440016 g0303 h0505 b111013 v3`。GMU context 已到达
  Ready，时钟序列 step 7 完成且 `f0`。
- `X7 S skip c7/0 p0 s1 i1`：命令数据库解析 `p0` 成功，但
  `ShengGmuBuildStartup()` 返回 `AdrenoHfiStartupInvalid`（`s1`），所以冷启动
  被跳过；尚未进入 `ShengGmuColdStart()`、`publishMetal()` 或
  `IOAcceleratorES` 发布。
- `[display state]` 仍全零，`prepare calls=0`；`backboardd` 仍因
  `EXC_ARM_DA_ALIGN` 退出（169.761s pid 65、206.405s pid 146、258.427s pid 172）。

**下一步**：检查 `ShengGmuBuildStartup()` 的 OPP 输入。记录在
`scripts/data/peridot-gpu-inputs.json` 的 `gpu_opps` 当前按频率降序排列，而
`AdrenoHfiArcVotes()`/`AdrenoHfiStartupValidate()` 要求频率和 level 升序；
`AdrenoHfiStartupValidate()` 会拒绝降序表。下一步把 GPU OPP 表规范为升序并
增加回归检查，然后重新打包验证 GMU 冷启动。

## 2026-12-25 OPP 与强固件修复：进入固件加载，phase 5 超时

**修法**：GPU OPP 表改为频率和 level 升序，
`scripts/prepare-peridot-gmu.py` 增加记录表顺序检查，
`tests/peridot/test_gmu_votes.py` 覆盖接受升序和拒绝降序。另将
`scripts/build-adreno740-kits.py` 的固件汇编目标从固定
`arm64-apple-ios17.0` 改为 `kernel_target.TRIPLE`；此前 arm64e 内核链接到了
弱空固件。新 `firmware.o` 的 Mach-O 为 `ARM64 E PAC00`，内核的 arm64e 切片中
`_native_adreno_firmware_image` 是 strong external 符号。

**真机结果**（capture `out/captures/20261225-021852-3acbe52519/`，临时
`fastboot boot`，未写入任何分区）：

- 镜像 SHA-256
  `3acbe52519ed700ea1f2170c56b63636229e0f70de4e0412fe51ead36abc4352`；kernel
  `source_sha256`
  `49ae8fd3df8020c9f5c16d6860cb35c8e3d115cb149141c4ca68917ebaab3160`。
- 持久 BootLog 归属通过；`A files=6 wr=6 same=0 fail=0 err=0 mount=5/0`。
- 持久槽位中短暂出现 `X7 S running`，随后为
  `X4 GPU m7 G1/0/0/0>G1/1/0/0`、
  `X6 P1 g0 k0 e0 t0 n0 0ms s0 h0 r0`、
  `X7 S6 ph5 h1 f0 H0 r00 a0 c0 v1`。
- `S6` 表示 `ShengGmuTimeout`，`ph5` 表示已释放 CM3 复位并轮询
  `REG_GMU_CM3_FW_INIT_RESULT`；`h1` 是完整固件哈希验证通过，`v1` 是初始
  reset/retention/RSC/HFI 状态检查通过。`f0`、`H0`、`r00` 表明固件没有设置
  init result，HFI 未就绪。
- `[display state]` 仍全零，`prepare calls=0`；未到 `publishMetal()` 或
  `IOAcceleratorES`，未出现 SpringBoard UI。

**下一步**：对照 SM8635/A740 的 GMU cold-start 序列，核对释放复位前的
TCM/icache 映射、启动配置和 CM3 时钟/复位极性，找出固件未写
`FW_INIT_RESULT` 的原因。

## 2026-12-25 A735 RSC/PDC 修正：phase 5 仍未前进

**修法**：`scripts/data/peridot-gpu-inputs.json` 改为 A735 的 RSC/PDC 分支：
`HIDDEN_TCS_CMD0_DATA+4=0x80000000`，sequencer memory 位于
`0x600..0x610`。`scripts/prepare-peridot-gmu.py` 不再从 A740 条件分支取值，
并新增 `validate_recorded_rsc()`；`tests/peridot/test_gmu_votes.py` 同时覆盖
正确序列和 A740 序列拒绝。

**真机结果**（capture `out/captures/20261225-025841-0b8a12551d/`，临时
`fastboot boot`，未写入任何分区）：

- 镜像 SHA-256
  `0b8a12551d5bd2c7932ca8b126b12c3113cd7b597de7a3fe26abc409ce381cbc`；kernel
  `source_sha256`
  `d8cc1aa2fb1e01d1e1b754e1d96e95cc15c2921b118a467c3e3def86ca9dedd6`。
- 持久 BootLog 归属通过；生成头已包含 A735 序列，但最终仍为
  `X4 GPU m7 G1/0/0/0>G1/1/0/0`、
  `X6 P1 g0 k0 e0 t0 n0 0ms s0 h0 r0`、
  `X7 S6 ph5 h1 f0 H0 r00 a0 c0 v1`。
- `[display state]` 全零、`prepare calls=0`，未到 `publishMetal()`、
  `IOAcceleratorES` 或 SpringBoard UI。

这说明 RSC/PDC 表不是 phase 5 的唯一阻塞。下一步检查分散页 GMU payload 的
cache 可见性：`kIOMapWriteCombineCache` 可能只设置映射选项，页本身仍是
可缓存属性，CPU 写入需要按实际物理 span clean 后 GMU 才能读到。

**失败实验**：capture `out/captures/20261225-024058-cc7af0f8d8/` 的镜像
`cc7af0f8d8f892344a65539ad5bc801af3902c8d1aaffd50baa7f52281c80098` 曾在每个
barrier 中按首物理地址清理整块 16 MiB，导致设备停在 `X7 S running`，持久日志
只到 10 秒并在约 420 秒后由 idle watchdog 回收；该改动已撤回。后续必须遍历
`NativeAdrenoMemory::spans()`，按真实 span 调用
`NativeAdrenoMaintainPhysicalSpans()`，不能按首地址和总长度清理。

## 2026-12-25 按 span 清理仍失败：改为页级 write-combined

**失败实验**：capture `out/captures/20261225-032633-a7c841d453/` 的镜像
`a7c841d453d780248f721a380c2e246d2350d65018ae6a7fbff1648f0db156a6` 使用
`NativeAdrenoMaintainPhysicalSpans()` 按真实 span 在每次 GMU barrier 中做
clean/invalidate。`[wc] maintenance passes=77 ms=6 MiB=128` 表明维护确实执行，
但设备仍停在 `X7 S running`，持久日志只到 10 秒，并在约 460 秒后由 idle
watchdog 返回 bootloader；该实现已撤回。

**新修法**：`NativeAdrenoGmuAllocator::allocate()` 在每个 payload 分配后调用
`NativeAdrenoMemory::makeWriteCombined()`，由 pmap 设置页本身的 write-combined
属性并清理/失效零页。CPU 写入因此直接到 DRAM，GMU 的 non-cacheable stage-1
映射无需每次 barrier 做 16 MiB 级物理 cache 维护。主机单测确认五个 payload
均为 write-combined，且释放时恢复默认属性；下一步重新构建并真机验证
`FW_INIT_RESULT`。

## 2026-12-25 write-combined 仍卡住：定位 phase

**真机结果**（capture `out/captures/20261225-034310-d6e95ccc1d/`）：

- 镜像 `d6e95ccc1d2ac9cd50dbe77421ab5b8d47e253a1c811145566254bc47ea231da`，
  source `0e16a683d3b6577af1a61446abbb057278697dcfdd088024a48b26b9f5addefe`。
- `[maint] alloc 10/32888`、`[wc] passes=47 ms=1 MiB=32`，说明额外的五个
  write-combined 分配维护已完成，且没有 per-barrier 16 MiB 维护。
- 但 `X7` 仍为 `S running`，持久日志只到 10 秒，设备约 460 秒后由 idle
  watchdog 返回 bootloader；未到 `publishMetal()` 或 SpringBoard UI。

**下一步**：已为 `ShengGmuConfig` 增加可选 `progress(cookie, phase)`，在
`ShengGmuLoadAndStartHfi()` 的 1..7 阶段、load 返回及 HFI 启动返回时报告。
`GpuPowerProbe` 将最后阶段显示在 `X7`，下轮可区分 phase 5、HFI 或返回后的
MMIO/`gpuOn()` 阻塞。

## 2026-12-25 phase 回调：卡在 phase 5，切换 GMU bank 2

**真机结果**（capture `out/captures/20261225-035803-b95965e8c8/`）：

- 镜像 `b95965e8c8e2f1180a26cd551cdab1127a8e8739dda1e3c81dcfc279ba5cd691`，
  source `f0bb560b598c4dd8ab281b8a13efcd39b56c59093350f3fa074d32a289a9b4c3`。
- 持久 `X7` 为 `S phase 5`，`[maint] alloc 10/32888`、`[wc] 47 passes/1 ms/32 MiB`；
  设备约 460 秒后由 idle watchdog 返回 bootloader。
- phase 5 排除了 HFI 和 `gpuOn()`，但仍可能是 `FW_INIT_RESULT` 轮询或失败后的
  `reset_after_failure()`。

**下一实验**：将 `GpuPowerProbe` 的 GMU context 从 bank 1 / ASID 1 改为 bank 2 /
ASID 3（stream 5、SMR slot 2 不变），与成功案例一致；若仍停在 phase 5，再给
`poll()`/`reset_after_failure()` 增加子阶段回调。

## 2026-12-25 bank 2 仍为 phase 5：增加 poll/reset 子阶段

**真机结果**（capture `out/captures/20261225-041236-451813029e/`）：

- 镜像 `451813029e6c0f0d8b3690c571bbd2415f5fc6b723d8c5211d8ba8ec50b4eeb2`，
  source `3d8d70c3a65125d1eb4c9b98aebc935d60020b21a356fa3c8e548f7c2f46b3fd`。
- bank 2 / ASID 3 后 `X7` 仍为 `S phase 5`，设备约 461 秒后由 idle watchdog
  返回 bootloader；bank 选择不是 phase 5 的阻塞原因。

**下一诊断**：在 `poll()` 中报告 fault 检查、寄存器读取、barrier 和 wait 的进入/
返回；在 `reset_after_failure()` 中报告 `SYSRESET=1` 写入、barrier 和回读的子阶段。
下一镜像的 `X7` 将显示 `S poll N` 或 `S reset N`，据此定位具体 MMIO 操作。

## 2026-12-25 poll 子阶段定位到 wait：改用局部有界自旋

**真机结果**（capture `out/captures/20261225-042714-9df485dd5c/`）：

- 镜像 `9df485dd5cc17057b812cb2a29d454bb815de8e3623ffddfa0485ac9b0cd3d80`，
  source `f37162235514419f86d869bc07ef81b1b7f0e4b6492c2532c5f4bb787677b2da`。
- 持久 `X7` 为 `S poll 6`：fault 读取、`FW_INIT_RESULT` 读取和 barrier 都已返回，
  最后进入的是 100 µs wait；设备仍由 idle watchdog 回收。

`coldWait()` 原先调用 `IODelay(100)`。单核启动配置没有 CPU idle latency 时，
该调用会走定时睡眠，100 µs 间隔可能被定时器粒度放大到远超 100 ms 的轮询预算。
现改为在 `GpuPowerProbe` 内用 `mach_absolute_time` 做有界自旋，不修改全局 CPU
idle 策略；下一轮可观察 poll 是否真正超时或 `FW_INIT_RESULT` 是否就绪。

## 2026-12-25 GMU 冷启动成功，阻塞推进到 `gpuOn()` 的 HFI wait

**真机结果**（capture `out/captures/20261225-044333-f9eec6e06c/`）：

- 镜像 `f9eec6e06c8c7221dcb492e224f3664cf5431f1827d4f1e10a5cdb69072170c0`，
  source `3271b727b5acd6a39934422c2ef653a647a62e520df9d9803f66d69706842a07`。
- `X7 S0 ph7 h1 f100 H1 r11 a0 c1 v0`，`X6 P0 g8 kc6 e0 t0 n4 0ms`：
  GMU 固件 hash、`FW_INIT_RESULT`、HFI ready 和启动 HFI 交换均成功。
- 设备仍未返回，随后由 idle watchdog 回收；`gpuOn()` 的首个频率投票仍通过
  `hfiWait` 调用 `IODelay(100)`，与上一轮 wait 同类。

已将 `hfiWait`、OOB ack 轮询、preemption 重试和 ring fallback 的短等待改为
`coldWait` 有界自旋，并在 `X7` 增加 `S gpuOn vote/oob/start` 阶段标记。

## 2026-12-25 `gpuOn()` 成功，停在 GPU context 连续页分配

**真机结果**（capture `out/captures/20261225-045757-3e67ef0fd3/`）：

- 镜像 `3e67ef0fd3bb4c418c787b1c42cfe83f59a4374dc789768ccb52b19858b427bb`，
  source `df82614536148108be8eda2e50bb276174ee03d2b9abe6528312f43e725a3351`。
- `X5 X v0/0 o3 x3>0 cf8222800 R00000001 H8 P1/1`，`X7 S gpuOn start`，
  说明 HFI 投票、OOB ack 和 GX 上电均完成。
- `X6 Q step 1 running`，即 `NativeAdrenoGpuContext::bringUp()` 的 `Allocate`。
  该路径的 11 个 buffer 仍要求物理连续，其中 Adreno735 preemption record 为
  0x225000 字节，碎片化时连续页扫描可能极慢。

GPU context buffer 现改用分散页分配，`NativeAdrenoGpuBuffer` 返回 backing
descriptor，`GpuPowerProbe` 通过 descriptor 建立完整 CPU 映射；分配循环增加
`0x100+i` 进度码，下一轮 `Q step` 可指出具体 buffer。

## 2026-12-25 GPU context Ready，CP 未从 ring 取指

**真机结果**（capture `out/captures/20261225-051357-f106dc0edd/`）：

- 镜像 `f106dc0eddd1ea38d216f1efc9731e2821790dfbd43f44223ea1d8ce7b3081cb`，
  source `a1a1b95a25be5315f8b1904c74a089e1e73541aca325038743588995585695e3`。
- `Q s7 st0 k0/0 p5e1 r4v1 n82`，`X7 C6sent R800005 I200 F0 r0/11 m0/0 s400`：
  CP init 已提交，但 CP 的 RPTR 未从 0 前进到 WPTR 11，200 ms 后超时。
- 同轮 `backboardd`、`SpringBoard` 均已有进程栈和退出记录，但未发布 Metal 服务。
  随后用 `sheng-gpu-llcc=0` 复测（capture `20261225-052825-e74938cdbf/`）仍是
  `R800005` 与 `r0/11`，已撤回该 boot arg。

下一镜像在 CP wait 超时时把 `CP_INTERRUPT_STATUS`、`CP_PROTECT_STATUS`、
`CP_STATUS_1`、`CP_RB_BASE/CNTL`、`CP_SQE_INSTR_BASE` 和 `CP_SQE_CNTL`
读回写入 `msgbuf`，以区分 CP 硬件错误、保护错误和取指配置问题。

## 2026-12-25 CP 报 illegal instruction：GPU buffer 改为 write-combined

**真机结果**（capture `out/captures/20261225-054538-dc97a1eb5c/`）：

- 镜像 `dc97a1eb5c8b58ecb203f4a4f7929d9425c83a4660a639374c58de086db948e2`，
  source `4aeebc0b747add881513af45f42bfdf4819e05d5b64d0fd46ef00194efe30ee6`。
- `msgbuf`：`UKE GPU CP wait status=1 seen=0 R=800005 I=200 F=0 CI=80
  CP=0 S1=80000006 RB=200000 RC=20c SB=100000 SC=1`。
- `CI=0x80` 是 `CP_ILLEGAL_INSTR_ERROR`；RB 基址/控制与 SQE 基址/使能读回
  均正确，说明寄存器配置已写入。

GPU context 的 11 个 buffer 仍使用 `declareSynchronized()`，页属性为默认
cacheable，而 ring/SQE 发布只做 `DSB`，没有 cache clean；CP 可能读到陈旧的
零数据。现改为 `makeWriteCombined()`，使页属性与 SMMU 的 Normal non-cacheable
映射一致，并在超时日志中追加 `CP_SQE_STAT` 的 PC/header。

## 2026-12-25 GPU context write-combined 实验阻塞启动

**真机结果**（capture `out/captures/20261225-060421-d2dc917a5e/`）：

- 镜像 `d2dc917a5eada83df43c61df44c382b75cb4b29f32ebd72c038f7ade9fe21ab4`，
  source `f3ec3555bb04a6b53e3c4fdbbf6b24b39abcadfb5de402fe8df53f3d1a3f817d`。
- `msgbuf` 最后停在 28.28 秒的 launchd shared region，未出现 `UKE GPU LLCC`；
  持久槽的 `X0..X7` 全空，`[maint] alloc 0/0`，设备在 460 秒由空闲看门狗
  返回 bootloader。
- 用同一镜像复跑（capture `out/captures/20261225-061341-d2dc917a5e/`）得到
  相同结果，故不是单次启动抖动。

已把 11 个 GPU context buffer 恢复为 `declareSynchronized()`，保留
`CP_SQE_STAT` 超时诊断。后续只处理 CP 实际读取的 SQE/ring/memptrs 页，或验证
局部 CPU 映射策略，不再对全部 context buffer 改页属性。

## 2026-12-25 恢复启动并读取 CP SQE 状态

**真机结果**（capture `out/captures/20261225-062848-4cc2d4f1c7/`）：

- 镜像 `4cc2d4f1c70622ed9f41b50e3853c8c9082c2e3b6f9e7bf1173bfd448b34e931`，
  source `2652f6e29413aed267a491ee342fef86eab43af501c683392b1e7e1d451035ef`。
- 系统持续运行 220 秒，`backboardd` 与 `SpringBoard` 均有进程栈；GPU context
  完成，CP 仍报 `R800005 I200 CI=80`，未发布 Metal 服务。
- 超时新增读回为 `PC=0 HDR=0`。其中 `HDR` 仍读取了 `CP_SQE_STAT_ADDR=0`，
  不能作为 header；下一轮将地址切到 1 后再读。

GPU context 页已恢复默认 cacheable，但 CPU 映射使用 write-combined 视图；
CPU 写入的 SQE/ring 可能仍被默认 cacheable 的物理页缓存别名遮住。现只在
CPU 写完 SQE、ring、memptrs 和 power-up 列表后按 descriptor 的物理段执行
clean/invalidate，CPU 读 fence 前执行 invalidate；不改变页属性。

## 2026-12-25 CP 取指与首条命令成功，scratch 读前缺少 invalidate

**真机结果**（capture `out/captures/20261225-064721-a3bc50d724/`）：

- 镜像 `a3bc50d724b6bbf07722fce1da632bbe8d01151aa166e5bf9fa1db620cf415ed`，
  source `fecbd8fd8cd397a6a623d154ebcef4fde70994ba88e518972e2fa0ea4f4c9702`。
- 系统运行 202 秒；`X4 H2 R1 I100000 F0 r1c/1c` 表明 CP 空闲且已消费到
  WPTR，`I=0x100000` 是 `CP_CACHE_FLUSH_TS` fence 中断。
- `[ring]` 记录 `fence=1 ring 0..11 words=17` 与
  `fence=2 ring 11..1c words=11`：CP init 和 `CP_MEM_WRITE` 两条提交都已
  完成，不再出现 illegal instruction。
- 探针未继续到 zap/Metal，因为 `CP_MEM_WRITE` 后直接读取 CPU 映射的 scratch
  页，没有先 invalidate 该页的旧 cache 行，读回的仍是 0。

现于 scratch fence 完成后对 buffer 4 执行物理页 invalidate，再判断 GPU 写入
的 `0x5e9a740`。

## 2026-12-25 scratch 提交前仍有 CPU 脏行

**真机结果**（capture `out/captures/20261225-070611-7accd9527a/`）：

- 镜像 `7accd9527afaa0f14770dbce2ba0672e79af2be5e5764904c9b1ad7bc6804145`，
  source `72800460167c5ec7371e05007b978c125af967d8539d1879736644a19c0f93f8`。
- 系统运行 250 秒，`[ring]` 仍为 fence 1/2，`X4` 仍为 `r1c/1c`；读前
  invalidate 没有让 scratch 判定通过。
- 提交前 CPU 执行 `scratch[0]=0`，可能在 cacheable 物理页上留下脏行；
  读前直接 invalidate 时，该脏 0 可能回写并覆盖 GPU 写入。

现删除 CPU 预写 0，提交前对 scratch 物理页执行 clean-invalidate，GPU fence
完成后再 invalidate 并读取。

## 2026-12-25 提交前 scratch clean-invalidate 阻塞

**真机结果**（capture `out/captures/20261225-072324-6292284f27/`）：

- 镜像 `6292284f27ffa7480d7376223f23fc61a123ea348d2483f0777932511062b26b`，
  source `fd871a19351b1aa803289882c69d792b4262d811027d1ac34ce580e30be5fb9c`。
- `msgbuf` 到 `UKE GPU ADDON` 后停止，持久槽只到 12 秒且 `X0..X7` 全空，
  463 秒后由空闲看门狗返回 bootloader。
- 同镜像复跑（capture `out/captures/20261225-073213-6292284f27/`）结果相同，
  确认是提交前 scratch `clean-invalidate` 引入的阻塞。

现撤回提交前的 CPU clean-invalidate，也不再写 scratch；该页在分配阶段已由
`declareSynchronized()` clean-invalidate，CPU 保持不触碰，只在 GPU fence 后
invalidate 并读取。`cpRow` 同时写入 `msgbuf`，后续可看到最后到达的 CP 阶段。

## 2026-12-25 CP 与 scratch 全部成功，阻塞转入 zap

**真机结果**（capture `out/captures/20261225-074631-021676b7ca/`）：

- 镜像 `021676b7cae2a529a413e04185dd0cd8cafb4b9abf8d1dc34519fde9b7db330`，
  source `03e363a82f483c2abad92848693944fae03c85630f08cde76677fde831180300`。
- `msgbuf`：`C6sent Rc00015 I0 F0 r2/11`，随后
  `C10ok R1 I100000 F0 r1c/1c m1c/2 s400`；CP init、`CP_MEM_WRITE` 与
  scratch 值均成功。
- 之后没有更多探针日志，系统在 463 秒后由空闲看门狗返回 bootloader；
  说明阻塞发生在 C10 后的 `zapAndSecure()`，不再是 CP/cache 路径。

下一镜像让 `zapRow` 同时写入 `msgbuf`，以定位 ELF/metadata、init_image、
mem_setup、auth 或 secure-mode fence 的具体停点。

## 2026-12-25 zap 完整成功，进入 IRQ 阶段

**真机结果**（capture `out/captures/20261225-080059-561f8c7523/`）：

- 镜像 `561f8c7523e85bd5a251933b049fe1ab663ee100643a61817dab60b71310a4da`，
  source `e89bcea6c4db13d61aec0e370854a325c32b0079e4b77f966bf0b0838dbca468`。
- `msgbuf` 依次记录 `Z1..Z7` 和 `Z9/4 i0.17.2 ... s0`，随后到
  `UKE GPU ADDON`，无更多日志并返回 bootloader；zap 已完整成功。
- 下一阻塞在 `irqAndTimer()`。该函数先做诊断性 `CP_MEMCPY` 并再次写 scratch，
  然后才挂 GPU 中断。

现将 `CP_MEMCPY` 诊断默认关闭（`sheng-gpu-memcpy=1` 可重新启用），并记录入口、
IRQ attach 和 NOP fence 阶段，优先推进所需的中断与 Metal 路径。

## 2026-12-25 IRQ attach 成功，使能后立即停住

**真机结果**（capture `out/captures/20261225-081613-53fe8083ee/`）：

- 镜像 `53fe8083ee5820f9f81e6be5f45b7fa04f0f3a3279f6f3e24cacbb60b84b87a9`，
  source `88b8cc43ae5ea15e5edc04ccb5a34fb4c2e19e8c74b428d58f9ce19c669c6f06`。
- `msgbuf`：`I0 enter`、`I1 memcpy=-100`（诊断已关闭）、
  `I2 attach=0 readback=a003 router=0`；没有 `I3`。
- 说明 SPI 332 已成功启用，阻塞发生在随后 20 ms 等待或首个 NOP fence；
  attach 前 `CP_CACHE_FLUSH_TS` 仍为 pending，使能后可能立即形成中断风暴。

现于 attach 前读取并清除 `RBBM_INT_0_STATUS` 的 pending 位，并在 20 ms 后记录
中断计数与状态；下一轮可区分中断风暴和 NOP fence 阻塞。

## 2026-12-25 清除 pending 后使能 IRQ 仍阻塞

**真机结果**（capture `out/captures/20261225-083042-0cbedcee24/`）：

- 镜像 `0cbedcee24cdf874290a90c8b0d0839400509ebfe02eb8818ca66519f1e00ac1`，
  source `932d531cf14c889586b0970d07ed4e13f46dbac8245c23252b876a7c72ea7705`。
- `msgbuf`：`I2 preclear=100000 now=0`，随后
  `I2 attach=0 readback=a003 router=0`，仍没有 `I2a`。
- 因此阻塞不是 pending 位立即触发；使能 SPI 332 后发生的事件本身就阻止
  20 ms 等待返回。

GPU IRQ 只用于加速 fence 完成，驱动在无 IRQ 时已有定时轮询路径。现默认关闭
SPI attach（`sheng-gpu-irq=1` 可恢复），继续验证 NOP fence、wrapper 和 Metal
发布；GPU 中断本身作为后续性能/稳定性问题单独处理。

## 2026-12-25 轮询 NOP fence 成功，进入发布流程

**真机结果**（capture `out/captures/20261225-084530-7844d09e62/`）：

- 镜像 `7844d09e6226e86d4fe67e1f0e6b10fe3dd99b00ad5f9929fdd3a5fb7c13c34c`，
  source `da4401f3f6272a4c623237b075a6f72ac208b4836bb3400ae44b4cba0daba21d`。
- `msgbuf`：`I2 disabled`，随后 `I3 fence=1 count=0/0 seen=0`，证明无 IRQ
  的轮询 NOP fence 正常完成。
- 之后没有 `UKE GPU Vulkan` 日志并最终返回 bootloader，阻塞在
  `publishAndWrapperTest()` 前半段。

下一镜像记录 attach、preemption、coherence、timer、aperture 和 publish 各阶段，
定位具体阻塞点。

## 2026-12-25 I3 后仍停在 irqAndTimer 尾部

**真机结果**（capture `out/captures/20261225-090034-7615abf1a5/`）：

- 镜像 `7615abf1a58f09931528467dd3ac39e021342b07dbe7def944524affafd330c2`，
  source `b0ea643bbcbbab31d95269f9b4f73f235b1a5c6edd0dfecabf274e7d684ada14`。
- `msgbuf` 到 `I3 fence=1 count=0/0 seen=0`，但没有 `P0`。
- `I3` 位于第二个 `IOSleep(20)` 之前；该等待原本只给 IRQ 留时间，轮询
  fence 已完成后没有作用，却使函数未返回。

现删除 `I3` 后的 20 ms 等待并增加 `I4 done` 返回日志。

## 2026-12-25 删除等待后 Z7 阶段出现可复现回归

**真机结果**：

- 镜像 `5037c46aa6a05e4145a0dbe731d7c1f04cf52a35f6ec176f95cc422bea35e5b0`，
  source `7f2a446afc394856661af9bb0eb2b90116d3f7e43e2925b21da4cd1af5b0fad1`。
- capture `out/captures/20261225-091552-5037c46aa6/` 与复跑
  `out/captures/20261225-092445-5037c46aa6/` 都停在 `Z7/4`，未再出现 `Z9`；
  两轮持久日志都只到 10 秒。
- 源码改动只在 `irqAndTimer`，但删除 `IOSleep` 后镜像在更早的 zap secure-mode
  fence 阶段稳定挂起，表现为布局/时序敏感的回归。

现恢复 `IOSleep(20)` 代码，但仅在 `sheng-gpu-irq=1` 时执行；默认轮询路径不等待，
同时保留 `I4` 日志。下一轮验证能否回到 `I3→I4→P0`。

## 2026-12-25 Z7 成功后卡在两秒诊断等待

**真机结果**（capture `out/captures/20261225-094011-fe265f6e31/`）：

- 镜像 `fe265f6e318aedcf69f04763bcd5b198fcd90baf1bbcda6bdcacab3d6d387f26`，
  source `6a95749f0d748c88b0ad303b4315ec2575aff3fa47491e966b518ba1a4ec9893`。
- `msgbuf` 到 `Z7/4 i0.17.4 m0.0.0 a0.1.0 s0 f0`，未到 `Z9`。`s0` 是
  secure-mode fence 的返回值，表示 fence 已成功；`Z9` 在 `zapEnd()` 的
  `IOSleep(2000)` 后记录，因此阻塞点是这段只用于等待空闲页统计的诊断睡眠。
- 现移除该睡眠，fence 成功后立即记录 `Z9`，继续验证 `I4` 和发布阶段。

## 2026-12-25 删除 zap 睡眠导致启动布局回归

**真机结果**：

- 镜像 `943460ebe5e5d5bf0119db41802b1d86e1939b45f8c6ee12f9f9d52d7f845570`，
  source `741df4cd1b38ad4d71bf3a8bf9a2ba2c2cd0899d4a5cf37da2647e9ceadef940`。
- capture `out/captures/20261225-095543-943460ebe5/` 与同镜像复跑
  `out/captures/20261225-100434-943460ebe5/` 都在 `27.9–28.4s` 的
  launchd shared-region 后停止，没有 `UKE GPU LLCC`，持久槽 `X0..X7` 全空。
- 删除 `IOSleep(2000)` 缩短了设备代码，镜像哈希变化后稳定出现早期停滞；
  这是此前已记录过的代码布局回归模式，不是 `Z7` fence 失败。

现改为 `IODelay(1)`：保留同样的单参数调用形态以恢复代码布局，但不再进入
secure-mode fence 后的睡眠路径；空闲页统计改为立即采样。

## 2026-12-25 IODelay 仍早期停滞，布局判断被推翻

**真机结果**：

- 镜像 `a9902da82fa026b146dd815241dd2003d912e3542481726584e7913c3e628c31`，
  source `b8a9fd7bef110bf584fa7df028365519697677b63adb91ce47012d6311fc4681`。
- capture `out/captures/20261225-102105-a9902da82f/` 与复跑
  `out/captures/20261225-104012-a9902da82f/` 都没有 `UKE GPU LLCC`，在
  `28.1–28.4s` 的 launchd shared-region 后停止，持久槽 `X0..X7` 全空。
- 同时原样复跑归档的 `fe265f6e318aedcf69f04763bcd5b198fcd90baf1bbcda6bdcacab3d6d387f26`
  （capture `out/captures/20261225-103023-fe265f6e31/`）再次到达
  `Z7/4 i0.17.3 ... s0`，没有到 `Z9`。
- `fe265…` 与 `a990…` 的 Mach-O 对比：`__TEXT_EXEC` 只有 `zapEnd` 的
  3 个字节不同（`IOSleep(2000)` 改为 `IODelay(1)`），其余原生函数地址布局
  完全一致；`__PRELINK_TEXT` 只有 48 字节构建期摘要不同。因此“删除调用导致
  地址布局回归”的早期判断不成立，早期停滞与具体代码内容/镜像摘要或设备
  启动状态有关，尚不能归因于 GPU 逻辑。

现恢复 `IOSleep(2000)`，优先用运行期启动参数跳过 zap 路径，避免再次改变
原生内核字节，同时保留可归因的 `Z7` 复现基线。

## 2026-12-25 运行期跳过 zap 以继续发布探针

重建恢复 `IOSleep(2000)` 后，`kernel.macho` 的 source 再次精确回到
`6a95749f0d748c88b0ad303b4315ec2575aff3fa47491e966b518ba1a4ec9893`，与归档
`fe265…` 内核一致。`board.toml` 临时在 `sheng-gpu-power=9` 后加入
`sheng-gpu-zap=0`，使 `probeThread` 跳过 `zapAndSecure()`（也跳过其尾部
睡眠），直接验证 `irqAndTimer` 与发布阶段。

`scripts/peridot-timed-test.py` 允许这一可选启动参数，并要求该字符串确实
存在于 boot image 中；未携带该参数的旧镜像仍按原规则校验。该配置只用于
定位 `I4/P0…P7`，不表示 zap 认证或 secure-mode 退出已经完成。

## 2026-12-25 跳过 zap 后到达 P6，CP 表切换探测超时

**真机结果**（capture `out/captures/20261225-105728-869577bc83/`）：

- 镜像 `869577bc83067a91778050e6bafeb20d6c0f35c963dcd570a6e9eb03a2f79ed3`，
  source `6a95749f0d748c88b0ad303b4315ec2575aff3fa47491e966b518ba1a4ec9893`。
- `msgbuf`：`C6sent/C10ok` 后直接 `I0`、`I1`、`I2 disabled`、`I3 fence=1`、
  `I4 done`、`P0 enter` 到 `P6 publish`；没有 `Z` 行（`sheng-gpu-zap=0`
  跳过 zap），也没有 `P7`。
- 持久槽：`[gpu tables] ... cp 1 ... live 1 ...`，
  `[gpu preempt] ... check 0 0 0 e00002d6 ffffffff f7`。即
  `checkCpSwitch()` 的 createVm/probeBuffer/submit 均成功，但 `waitAll`
  返回 `kIOReturnTimeout`，`readTtbr0` 未执行，探测 VM 未释放。

随后核对 Linux mainline `a6xx_set_pagetable()`：正常路径是在 ring 中发送
`CP_SMMU_TABLE_UPDATE`，把 TTBR0 写 memstore 只用于调试/抢占；UniXNU
`docs/drivers/adreno740.md` 也以 mode 2 为参考。已完成移植的 uke 使用
`sheng-gpu-preempt=2` 且没有 `gpu-ttbr`；fuxi 只在诊断阶段临时用过
`gpu-ttbr=1`，修好 ZAP 后已移除并确认 `tableMode=2`。因此 `gpu-ttbr=1`
只是强制 CPU 写 TTBR0、绕过 `checkCpSwitch()` 的诊断回退，不是 peridot 的
必需配置，也不应作为最终桌面路径。已从 `board.toml` 移除；下一步保持
mode 2，定位 peridot 的 `checkCpSwitch()` `waitAll` 超时。

## 2026-12-25 默认 ZAP 的 Z7→Z9 卡点与上游 boot-latency 模式

恢复默认 ZAP（移除 `sheng-gpu-zap=0`）并把 `probeThread` 提到
`MAXPRI_KERNEL` 后，capture `out/captures/20261225-135057-e0b6cd3616/`
到达 `Z7/4 ... s0`，但仍没有 `Z9`。随后把 `zapEnd()` 的 2 s `IOSleep`
改成 `IODelay(1)` 的 capture `out/captures/20261225-140738-d44649330e/`
在 461 s 返回 bootloader，设备恢复 Android；持久日志结束在 launchd
shared-region，没有可归属的 `UKE GPU`、`Z9` 或 `P7` 行。这不能证明
高优先级或 `IODelay(1)` 带来进展，也不再把 launchd 调度饿死当作根因。

核对已完成移植：fuxi 的 `7bc5f55` 把固定 10 s probe sleep 改成可选
`gpu-delay-ms`（默认 0），导出 `native_gpu_metal_stage` 与
`native_gpu_probe_done`，并在 launchd/backboardd 前最多等待 8 s 让
AGXAccelerator 发布；`b638503` 直接删除 `zapEnd()` 的 2 s 睡眠。上游
没有提高 GPU probe 线程优先级，而是让 GPU 在用户态首次匹配
`IOAcceleratorES` 前完成发布。

## 2026-12-25 对齐上游的 GPU 启动时序

peridot 现采用同一模式：恢复 `kernel_thread_start()`；`zapEnd()` 不再做
任何诊断等待；`probeThread` 的固定 10 s 睡眠改为可选 `gpu-delay-ms`
（默认 0）；并导出 `native_gpu_metal_stage`/`native_gpu_probe_done`。

首次同时加入 fuxi 的 8 s 等待后，capture
`out/captures/20261225-142526-9a0cff5f0d/` 在 449.5 s 返回 bootloader，
但 BootLog 头仍是上一启动 ID，无法归属任何 GPU 阶段。`bsd_autoconf()`
里的阻塞等待因此移除，不把它作为 peridot 的启动同步点；保持 GPU 立即
启动的 capture `out/captures/20261225-144404-3231c7da62/` 同样没有写出
新 BootLog 头，并在 449.3 s 返回 bootloader。无延迟的 GPU 初始化会在
`bsd_autoconf()` 后半段与启动路径竞争；上游保留的 `gpu-delay-ms` 是
合适的板级调节点。peridot 在 `board.toml` 设置 `gpu-delay-ms=1000`，
的 capture `out/captures/20261225-145543-a8f701f99f/` 已写出新鲜
BootLog，但停在 `bsd_autoconf: calling kminit`（23.95 s），仍没有
`UKE GPU` 行，说明 1 s 仍不足。现改为先前实机证明安全的
`gpu-delay-ms=10000`；与旧代码的差别是 Z7 后的 2 s 睡眠已经删除，
GPU 线程不再让出给 launchd 的 `fcntl` 自旋。但使用普通
`kernel_thread_start()` 的 capture
`out/captures/20261225-150715-5460fc3a23/` 仍没有 `UKE GPU` 行，
launchd 又停在 `fcntl`（优先级 37）；说明探测线程在 10 s 后醒来时已被
用户态内核态自旋挡住。现用 `kernel_thread_start_priority(...,
MAXPRI_USER + 1, ...)`，即优先级 64：高于 launchd，仍低于内核日志
线程的 81，避免 `MAXPRI_KERNEL=95` 饿死取证线程。但优先级 64 的
capture `out/captures/20261225-152741-4ab974d8fe/` 仍无 `UKE GPU` 行，
launchd 仍停在 `fcntl`；线程没有进入 GPU 路径。现改为
`MINPRI_KERNEL`（80），这是正常内核线程优先级，仍低于日志线程的 81。
保持 `sheng-gpu-preempt=2`、不使用 `gpu-ttbr=1`；下一轮验证连续
`Z9/4`、mode 2 的 `checkCpSwitch()`、`P7` 与 Metal 发布。

## 2026-12-25 核心合并 4a9aab78 与 RELEASE 诊断 ABI

`peridot/ios27` 已合并上游 `main` `4a9aab78c1f42c1819ad8e994da7743e4ad1e14a`，
合并提交为 `a566132ec52d5c586dd4ef219c3746178a6ed4ee`。本次新增并全部无冲突
应用的通用 arm64e 补丁为 `kqueue-wl-discover-only.patch`、
`jetsam-thread-wake-guard.patch`、`prelinked-corecrypto-start.patch`、
`rootvnode-union-refcount.patch`、`host-vm-stats-count-ratelimit.patch`、
`memwired-booter-size-accounting.patch`、`swapin-io-priority.patch` 和
`shared-region-size.patch`。

WSL 构建树重建了 RELEASE reference 与 DEVELOPMENT 内核。RELEASE reference
SHA-256 为 `6738b4557927256555ac4547ebea5594886e1a72c4526167eae5f5fd3613d825`，
最终 fileset candidate 为 `94897c1248c9662254e141772178fb2db855e118de14d3ae77269202480b2fd5`
（80,838,656 字节）。`kernel.json` 报告 `mapping_complete=true`、missing 0、
stubbed modules/targets/references 17/92/92，`loadable=false`、
`runtime_qualified=false`。对象检查确认 `vm_shared_region.o` 使用
`0x200000000`（8 GiB），`kern_exec.c` 包含 `root_ref_balanced` 路径，
`assym.s` 的 `BOOTSTRAP_TABLE_BYTES` 为 139264（34 个 4 KiB 页）。

首次打包在 `patch-xnu-entry-probe.py` 的 `proc_prepareexit` ABI 检查处失败：
旧检查只接受 DEVELOPMENT 布局（`p_exit_reason` 偏移 0x7a8、格式指针在
site-104）。RELEASE reference 的 `p_exit_reason` 偏移为 0x740，reason 路径的
`tst/csel` 顺序和格式指针位置也不同。脚本现同时校验 DEVELOPMENT 与 RELEASE
两套精确 ABI；RELEASE 打包成功，`critical exit grid` 安装在
`0xfffffff00a5d1230`，log wrapper 为 `0xfffffff00a2ff970`，flush 为
`0xfffffff00a8d81a0`，`critical_exit_pid_format=true`。

最终诊断镜像
`bd05edbb3dcfdb6d8c553f152273492f62f39b8dbe1bafcc7012581429c6e3f2`
（102,928,384 字节）通过 `peridot-timed-test.py --archive-only`，验证后的
boot inputs 保存在 `out/artifacts/driver-fileset/boot-inputs/bd05edbb3dcfdb6d8c553f152273492f62f39b8dbe1bafcc7012581429c6e3f2/`。
本轮只做主机构建与归档校验，未执行 fastboot/ADB，也不声称真机启动结果。

## 2026-12-25 RELEASE arm_vm_prot_init TrustCache panic 二分与 DEVELOPMENT 恢复

`bd05edbb` 及后续基于 RELEASE candidate `94897c12` 的真机尝试均在 150s 左右触发 120s 绝对看门狗硬复位 (`persist.sys.boot.reason.history` 记录 `bootloader,<ts>`, `vendor.minidump.crash_reason=other_hardreset`), BootLog 未变化只说明 XNU 未到达 `sheng-log`, 摄像头中残留的 UniXNU 菜单为旧 framebuffer 内容.

新增 `build-peridot-entry.py --reset-symbol/--reset-symbol-in` 逐点二分确认:
- `mmu_enable` (`0ca5219e`, 52.96s), `arm_init` (`b203b711`, 54.74s), `PE_init_platform` (`f5798ad8`, 56.56s), `cpu_init` (`535f9f9c`, 56.77s), `processor_bootstrap` (`95d6b9fe`, 56.22s), `arm_vm_init:vm_set_page_size` (`014f6595`, capture `20261225-195124-014f659574`, 56.84s) 均正常返回.
- `arm_vm_init:arm_vm_prot_init` (`e5302342`, capture `20261225-194455-e53023420b`, 150.43s) 与 `arm_vm_init:set_mmu_ttb` (`138878e5`, 150.97s) 未返回.

源码核对确认 `osfmk/arm64/arm_vm_init.c` 的 `arm_vm_prot_init()` 在 `#if !(DEVELOPMENT || DEBUG)` 下要求 `/chosen/memory-map/TrustCache` 位于 `segLOWEST` 之前, 而 `DarwinBoot` 的 `PlaceImage()` 将 `TrustCache` 置于内核之后, 导致 RELEASE 内核无条件触发 `panic("TrustCache region is in an unexpected place")`. 其余已工作 OS profile (`ipados-27.0.1-24A446`, `macos-27.3-26C5035r` 等) 均以 `DEVELOPMENT` 内核做 prelink, 仅 `ios-27.0.1-24A446/profile.toml` 误指为 `RELEASE`.

核心提交 `5b749c712a840b417ff5311be1eb8258d9e92029` 已将 `ios-27.0.1-24A446/profile.toml` 恢复为 `mach.development.bcm2837.unstripped.noctf`. 同步 rebase pairing-pin (`9541` 函数 / `794` 数据项) 并更新 `reference_sha256` 后, 新 DEVELOPMENT candidate `eccd0492690e1b3bd0f1bbf193c0cea88ad02fc209fdb27df068bc0f8f7d76da` (84,541,440 字节) 达到 `unresolved=0, stubbed=92`. `patch-xnu-entry-probe.py` 补齐 `add_init_reason_grid` 零填充重定位与 `___stack_chk_fail` 调用点 LR 捕获.

真机运行 `dev-4a9aab7-80s` (`7c7c19f99897f897521c1d3446496a9229a7cb7ae5d5cd078b356a98ed2dcef6`, capture `20261225-200342-7c7c19f998`) 立即越过 `arm_vm_init`, 回收全新持久 BootLog (`boot_id=507436635`, `msgbuf=27270` 字节), 完整挂载 OS / SystemOS / Data 并进入 `launchd` (pid 1, `cs_native4k_prepare`). `t=10s` (`gpu-delay-ms=10000`) 触发 GPU `probeThread` (`MINPRI_KERNEL=80`) 进入 `GMUCTX step 6 running` 后, 摄像头帧 `full29.jpg` 出现致命网格 `0x272d907c` (`"stack_protector.c"` = `__stack_chk_fail()`), 随后由 120s 看门狗拉回 fastboot. 下一步通过 `___stack_chk_fail` LR 钩子锁定栈溢出函数并评估引入 `cshash-native4k-lazy.patch`.


## 2026-12-25 修复 D17AP IOAcceleratorES 错绑与 GPU P7 publish=0 里程碑

通过 `___stack_chk_fail` 调用点 LR 钩子 (capture `20261225-201719-4bb47ba013`, 镜像 `4bb47ba0...`), 摄像头帧 `full50.jpg` 解码出精确返回地址 `0x4a14d994`, 指向 `0xfffffff00a14d990` 处的 `bl ___stack_chk_fail` (`com.apple.kec.corecrypto`). 根因是 `scripts/build-adreno740-accelerator.py` 沿用了 iPadOS 27 `J820AP` 的 `scripts/data/ioaccelerator-base-abi-24A446.json` (`collection_slide=0x1f000000000`, `0xfffffe000a14d990 + 0x1f000000000 = 0xfffffff00a14d990`), 导致 `AGXAccelerator` 构造时误跳入 `corecrypto`.

新增 D17AP `24A446` 实测 ABI 配置 `scripts/ioaccelerator-base-abi-d17ap-24A446.json` (`kernelcache_sha256=d99b7719...`, `collection_slide=0x0`, `IOAcceleratorES::gMetaClass=0xfffffff00af02018`, 构造函数 `0xfffffff009950cf0` / `0xfffffff009950d28`, 析构函数 `0xfffffff009950d60`, `getMetaClass=0xfffffff009950dd0`, 136 字节 / 168 vtable 项), 并在 `scripts/build-adreno740-accelerator.py` 中优先加载该配置、强制校验 `kernelcache_sha256` 与 `legacy-display-d17ap-24A446.json` 一致, 同时合并 `libAdreno740.a` 前自动清理旧成员保持幂等.

增量重链 `DEVELOPMENT` 内核 + Pass 2 prelink 产出 candidate `be40383ee2955779aae591dc280fd093fe25462dddce8db3579f963596f91c8e` (`unresolved=0, stubbed=92`, `IOAcceleratorES` 分支 owner 均为 `com.apple.iokit.IOGPUFamily`), 总构建时间仅 1 分 52 秒. 真机运行 capture `20261225-203311-175f11bff3` (镜像 `175f11bff30091ee8b20f42973967edaebcbc0d803ca38f51c30d6259aabab73`, `sheng-autoreset=80`) 零崩溃跑满 80s 并完整回收 41 slots / 37693 字节 `msgbuf.txt` 及 `kernel.rings.txt`:
- GPU 全流程 27ms 一次通过: `LLCC result=0`, `C6sent/C10ok`, `Z9/4 (i0.17.2, a0.1.0, s0)`, `I0..I4`, `P0..P6`, `NativeAdreno: external preflight enabled`, `UKE GPU P7 publish=0`, `UKE DCVS: 13 levels 500..1114MHz`, CP 页表模式 2 (`check 0, live 0, peak 1, fail 0`), `fence=8`, 0 hangs / 0 timeouts / 0 faults.
- `launchd` 耗时约 68s (`t=30.7s..98.4s`) 完成 `cs_native4k_prepare`, 随后 8s 内推进 31 个早期启动任务至 `launchd_cache_loader` 与 `init-exclavekit`, 到达 80s 后优雅自复位回 fastboot.
