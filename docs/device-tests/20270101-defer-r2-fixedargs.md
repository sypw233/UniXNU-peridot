# 2027-01-01 vm_compression_limit 恢复后的双开关启动

## 设备与镜像

- 设备：`cbaedb69`（peridot），只做临时 `fastboot boot`，没有刷写分区，没有调用摄像头，没有修改手机设置。
- 镜像：`F:/other_project/UniXNU-Group/.unixnu-work/artifacts/20261231-unified-verify/isolation/defer-r2-fixedargs/archive/peridot-xnu-entry-ram-only.img`
  - 大小 128,106,496 字节
  - SHA-256 `3d0476ac99659962f07af4097fb9dfc98f91b4d981c2f9dd1a05872218028500`
- `entry.json`：同目录 `archive/entry.json`
  - `kernel_args` 56 项 / 998 字节
  - 含 `vm_compression_limit=163840`、`peridot-iris=1`、`peridot-sensor-hid=1`、`peridot-wpss=3`、`fb-bgra=1`，各恰好一项
  - `kernel_missing_modules=0`、`kernel_missing_references=0`、`kernel_stubbed_modules=14`、`kernel_mapping_complete=true`
- 源内核：`F:/other_project/UniXNU-Group/.unixnu-work/artifacts/20261231-unified-verify/isolation/defer-r2-fixedargs/kernel/peridot-ios27-kernel.macho`
  - 99,172,352 字节
  - SHA-256 `3dc7235b8e1f7d4cc468cb57f2f854e8051b2aafd9359d6906340673fd2e32d5`
  - 对应仓库 HEAD `d9b5df13f8b05e64703fcbd25b70250d0348a651`（`peridot: sensor-hid 取内核 kext 锁前等待 bsd_init 完成` / 等 bsd_init 完成后再取 kext 锁）
  - 前一提交 `d284141`（`peridot: 把 Iris 状态分配与锁创建移入延迟工作线程` / 把 Iris 状态分配与锁创建移入延迟工作线程）
- GPU addon：`gpu_addon_sha256=8e5bce4d9db117c730f79b8070f1ba6fd769a59547dbaf7ecb2f98f43f55668f`，9 项，含 `vpu30_2v.mbn`

## 启动命令

在 `F:/other_project/UniXNU-Group/UniXNU-peridot` 下执行，外层由脚本控制超时：

```text
python -B F:/other_project/UniXNU-Group/.unixnu-work/scratch/20261231-unified-verify/isolation/round_boot.py \
  --serial cbaedb69 \
  --image F:/other_project/UniXNU-Group/.unixnu-work/artifacts/20261231-unified-verify/isolation/defer-r2-fixedargs/archive/peridot-xnu-entry-ram-only.img \
  --entry F:/other_project/UniXNU-Group/.unixnu-work/artifacts/20261231-unified-verify/isolation/defer-r2-fixedargs/archive/entry.json \
  --outdir F:/other_project/UniXNU-Group/.unixnu-work/artifacts/20261231-unified-verify/isolation/defer-r2-fixedargs/capture \
  --label defer-r2-fixedargs \
  --window-seconds 300 \
  --cdc-script F:/other_project/UniXNU-Group/.unixnu-work/scratch/20261231-unified-verify/capture_cdc_unified.ps1 \
  --cdc-seconds 330 \
  --ignore-ports COM5,COM6
```

## 启动结果

| 项目 | 实测值 |
| --- | --- |
| fastboot 探针 | `OKAY product='peridot'`，bootloader 确认 |
| 镜像下载 | 128,106,496 字节，3.086 秒 |
| boot 确认 | `acknowledged` |
| CDC 端口 | 37.41 秒枚举 COM3 |
| CDC 字节数 | 49,246 |
| 内核最后一行 | `[   28.174776]: union readdir: libexec lookup 0 step 0 error 0` |
| 返回 bootloader | 脚本记录 178.49 秒（未在 CDC 中单独取证） |
| 返回 Android | 约 235 秒（未采集 Android 侧启动时间） |
| `returned` 字段 | `null` |
| `direct_fastboot` | `true` |

## CDC 关键行

内核输出只覆盖大约 21.93–28.17 秒：

- `[   21.934669]: debug_log_init: Error!! gPanicBase is still not initialized`（出现两次）
- `[   22.858719]: sheng-log: process stack capture enabled`
- `[   24.017]: peridot-hid: kexts IOHIDFamily=0 IOHIDEventDriver=0`
- `[   24.018]: NativeHidInput:0x100000170 start`、`[   24.018]: IOHIDEventDriver start`
- `[   24.039]: peridot-hid: touch digitizer started=1`
- `[   24.175]: PeridotThermal: f296 TSENS v2 ready ... soc=32.9C`
- `[   24.176075]: [wpss] publishMac(02:86:35:67:50:01): chosen=1 wlan=1`
- `[   24.176075]: peridot-sns-hid: bring-up thread started`
- `[   25.410]: sheng bring-up watchdogd launch policy: 0`
- `[   28.070]: [spawn1] ... MobileAssetEarlyBootTask`
- `[   28.140]: ... cc_fips_test`
- 最后一行：`[   28.174776]: union readdir: libexec lookup 0 step 0 error 0`

`[INIT]` 区块：

- `[INIT] SENSOR-f348: stg=0 ipcrtr=0 ...`
- `[INIT] IRIS-f393: uninit`
- `[INIT] BT-f334: stg=0 err=0 ...`
- `[INIT] PROBE16K-f528: cores=7/7 liveMask=0x7f ...`

在已抓到的 CDC 输出中没有 `[iris]` 行，没有 `[sns-hid]` 行，也没有 `panic` 行；只看到 `gPanicBase` 未初始化的早期提示。

## 持久 BootLog

- 启动前：`boot_id=436987760`、`slots_written=79`、`uptime_s=156`、`rounds=79`、`phase=5`
- 启动后：`boot_id=438716622`、`slots_written=79`、`uptime_s=156`、`rounds=79`、`phase=5`、`write_errors=0`
- 拉取日志仍是 `untagged-1a2648ce`，内容为旧的 `stage:sleep_begin round:79 phase:sleep uptime=156s`。

这说明本轮内核只更新了 BootLog header 的 `boot_id`，没有写出新的完整槽位；因此不能从持久 BootLog 读取本轮阶段行，只能用 CDC 结果。`persistent_report_rc=0`。

## 结论

1. 恢复 `vm_compression_limit=163840` 后，之前无任何输出的镜像这次启动到了 28.17 秒的 launchd 阶段，CDC 有 49,246 字节输出。此前在照片中定位到的 `_kmem_scramble_ranges+0x578` 早期 panic 没有再出现，说明缺少 `vm_compression_limit` 是那次零输出失败的至少一个原因。
2. 双开关镜像仍未完成启动。28.17 秒之后没有新的内核或 CDC 输出，没有进入桌面，也没有新的完整 BootLog 槽位。
3. `peridot-sns-hid` 的 bring-up 线程在 24.176 秒启动，但没有后续 `[sns-hid]` 遥测行，也没有 HID 设备枚举或报告。22.5 秒挂起的位置向后移动到了 28.17 秒，但挂起仍未消除。
4. `[INIT] IRIS-f393: uninit` 说明本轮没有看到 Iris 阶段推进；没有 `[iris]` 的 `stg`/`err` 行。GPU addon 的固件是否安装、VPU30 是否加载均未观测。
5. 本轮两个开关同时打开，无法仅凭这份日志区分是 `peridot_sensor_hid_probe` 还是 `peridot_iris_probe` 的后续工作造成 28.17 秒后的停止。

## 未观测项

- 桌面、SpringBoard、Cryptex stage、DFPS、flips/copy/mapfail、GPU hangs/faults、BT `stg=6`、WPSS 数据面、USB 回归均未观测。
- `[iris]` 的 `stg=1`、`err` 和后续阶段未观测。
- `[sns-hid]` 的 `sub=`、`native_modload_kext_waits`、`watchdog busy/lost`、HID 枚举和报告未观测。
- 持久 BootLog 没有本轮完整槽位；阶段行不可从持久日志读取。
- 178.49 秒回 bootloader 只来自脚本日志，未在 CDC 中单独取证。

## 下一步

- 若业主授权，下一轮只加 `peridot-sensor-hid=1`（保持同一内核、B6 参数和 `vm_compression_limit=163840`），确认 `[sns-hid]` 行和 28 秒停止是否仍然出现。
- 之后只加 `peridot-iris=1`，确认 `[iris]` 是否能从 `uninit` 进入 `stg=1` 并报 `err`。
- 在这两条路径分开之前，不把 28.17 秒后的停止单独归给 Iris 或 sensor-hid。

## 证据路径

- capture：`F:/other_project/UniXNU-Group/.unixnu-work/artifacts/20261231-unified-verify/isolation/defer-r2-fixedargs/capture/`（`summary.json`、`cdc.bin`、`persistent/`、`persistent-before/`）
- 镜像与 entry：`.../isolation/defer-r2-fixedargs/archive/`
- 打包日志：`.../isolation/defer-r2-fixedargs/logs/pack.log`
- 离线校验：`peridot-timed-test.py --archive-only` 通过，输出 `Verified boot inputs saved in out\artifacts\driver-fileset\boot-inputs\3d0476ac99659962f07af4097fb9dfc98f91b4d981c2f9dd1a05872218028500`