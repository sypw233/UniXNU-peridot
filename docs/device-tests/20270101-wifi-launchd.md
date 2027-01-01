# 2027-01-01 Wi-Fi launchd cache 与 supplicant 挂载临时启动

## 设备与镜像

- 设备：`cbaedb69`（peridot），只做临时 `fastboot boot`，没有刷写分区，没有调用摄像头，没有修改手机设置。
- 镜像：`F:/other_project/UniXNU-Group/.unixnu-work/artifacts/task_8b0ae5e70b5f-r1-20270101-1339/archive-rebuilt/peridot-xnu-entry-ram-only.img`
  - 大小 128,106,496 字节
  - SHA-256 `a5de2c48db0c63e118513ab58d270c1e28dcb93a6f70acb688333c4172011a5e`
- 源内核：`archive-rebuilt/kernel.macho` 来源哈希 `e48ba7c9dc359cf79524b87462393f3f6b777766e45605f2a18840a14014750a`（内核最终哈希 `234096a8e47dc491d8b6833a21d07392464a8160df41f2f5438c144dfb99e10d`）。
- `entry.json`：56 项 / 999 字节 `wait600rc` 参数，含 `peridot-wpss=3`、`sheng-gpu-preempt=0`、`gpu-delay-ms=9000`，与 `task_wait-r2-20270101-1110/archive/entry.json` 逐字节一致；autoreset 570s、watchdog idle 600s / max 900s / grace 15s、diag_export 0。
- GPU addon：`task_7f5157bcb493-r1-20270101-1335/out/out/gpuaddon.bin`，4,525,792 字节，SHA-256 `b63902d54abb936c05fe0fc29a1295ed602ec82c732dd3d634c7e984e713afea`，12 个条目（含 `xpc/launchd.plist`、`xpc/launchd.plist.sig`、`wifi-bin/unixnu-wpa_supplicant`、`etc/wifi/wpa_supplicant.conf`、`daemons/org.unixnu.wifi.supplicant.plist`）。
- owner trust：`task_7f5157bcb493-r1-20270101-1335/out/out/owner-trust.bundle`，95,152 字节，SHA-256 `071c867a8ddd44f83b0ad5895617c2de66f47711843a64e36df4bf925416c3e0`，3 个模块、5 个哈希（含 supplicant `0f4f04c7158fb638143a1c3ec8cab77466d1c0e6` flags `02000500` 与 cache `dc83556c511375dbcc93f65e4d77f6b57915daff` flags `02000000`）。
- 内核补丁：`patches/xnu/peridot-wifi-launchd-cache.patch`（SHA-256 `465d5d74f02e5edb9cdbaf4fa1323e3b7eddbc2ee53221c989c8451b14bd7f44`），挂载 `/private/var/ngpu/wifi-bin` 到 `/usr/libexec`。

## 启动与证据回收

- 14:08:22–14:08:25 通过 `peridot_fastboot.py` 验证 `OKAY product='peridot'` 后传输镜像并收到 `IN OKAY boot`，结果 `acknowledged`；仅此一次临时 `fastboot boot`，未刷写、未持久化。
- COM3 原始日志 `logs/com3.bin` 572,864 字节，解码 `logs/com3.txt` 4,102 行；采集脚本在启动后 37.264s 打开 COM3，14:18:14 因设备复位关闭。
- 启动前持久 BootLog：`capture/before/untagged-1b9e91e8`，boot_id `463376872`，uptime 571s，slots 286，rounds 286，errors 0。
- 本轮持久 BootLog：`capture/after/untagged-1950a8c4`，boot_id `424716484`，uptime 571s，slots 286，rounds 286，errors 0，msgbuf 131072B，phase 5/sleep。
- 14:18:17 通过 `peridot_fastboot.py` 发送 `reboot` 并收到 `IN OKAY reboot`；14:18:39 Android adb 就绪，设备保持 Android 状态。

## 已观测结果

| 项目 | 实测证据 |
| --- | --- |
| Wi-Fi 挂载 | COM3 `[24.682508] native-wifi-bin: union mount stage 5 status 0`；BootLog latest `[staged apps union] stage 5 status 0`、`[ext] A files=12 wr=12 same=0 fail=0 err=0 mount=5/0` |
| xpc/bin 状态 | COM3 `[31.716613] [ath11k] mount check: xpc=5/0 bin=5/0`；BootLog latest `[wpss] WPSS-f219: ... xpc=5/0 bin=5/0 ... ath11k(stg=5 sta=1 ch=102 bss=0 irqs=580 ctl=3/3 link=-)` |
| launchd cache / supplicant 任务 | COM3 `[28.984868] [launchd_cache_loader] Doing boot task`；`[28.985476] AMFI: [non-fatal] unable to accelerate context: com.apple.launchd_cache_loader`；`[33.1008307] AMFI: [non-fatal] unable to accelerate context: org.unixnu.wifi.supplicant`；未出现针对 launchd cache 或 supplicant 的 AMFI reject |
| 控制会话 | COM3 `[31.725403] ctl_register(org.unixnu.wifi.control) rc=0`；`[40.447016] WCN6750 RADIO READY! ... starting en0 (WifiNet)`；`[41.687277] ctrl client connected unit=1 session=3`；`[41.687736] wifi: native req op 7 session 3 gen 4 owner 3 gen 4 primary 1 radio 1`（6 次）；`[41.688636] wifi: native req op 8 session 3 ...`；`[ath11k] hb` 40 行（44.945857s–235.591311s）持续 `ctl(sess=3 conn=3 disc=2 acc=11 op=8 st=0)` |
| 桌面与显示 | BootLog latest `[dfps] st=4 ... hz=58.7->117.5 err=0`、`[direct scanout] flips 23559 mapped 31368 mapfail 0`、`[swap stats] validated 23562 kicks 38752 flips 23559`、`[gpu recovery] hangs 0 restarts 0 failed 0` |
| 其它基线 | BootLog latest `[cryptex os] stage=5 status=0`、`[bt] BT-f334: stg=6 err=0`、`[usb] mode=2 st=5 ... err=0`、`[watchdog] WD flags=3`、`UF reads=73415 failures=0`；无内核 panic、无 SMMU fault |

## 未通过或未观测项

- `wifi: ui op 267` 在整个 COM3 中 0 次；`wifi: radio`、`wifi: join`、`bss_seen`、`type 19/10/86 set`、`scan request` 均未出现，因此 `ui op 267` 是否不再返回 `-107` 未在设备上验证。
- 336.897530s–556.181802s 期间 wifid 反复发送 `type 483 set len 1 val 0 -> 102` 共 157 次、`type 485 set len 2 val 0 -> 102` 1 次，另有 481/383/539/542–548/572/582 等 set 均返回 102；Wi-Fi 开启路径仍未成功。
- `unixnu-wpa_supplicant` 进程是否实际启动或存活未单独取证；只有 AMFI 非致命记录和 launchd cache 执行记录。
- 设置应用图标加载结果与界面卡顿未做界面验证、未单独取证；摄像头按规则未调用。

## 后续未合入候选（不属本轮验证）

- `task_fa14a9d21dae-r1-20270101-1422` 的 WifiNet v3 候选补丁（SHA-256 `1359e118188903f1aa7ba666c407a27d21dfb0be0a36fa3bdd552405aed2bb70`）未获合入批准，本仓库未包含它。
- 该候选在 boot_id `489704710` 中使 `type 383/481/483/485` 返回 0、`ctl=2/2`，但 `ui op 267` 仍 0 次、Wi-Fi 仍未开启；不能作为本记录中已通过的依据。

## 证据路径

- 任务报告：`F:/other_project/UniXNU-Group/.unixnu-work/artifacts/task_8b0ae5e70b5f-r1-20270101-1339/REPORT.md`
- 采集与日志：`F:/other_project/UniXNU-Group/.unixnu-work/artifacts/task_8b0ae5e70b5f-r1-20270101-1339/capture/`、`.../logs/`
- 镜像与 entry：`F:/other_project/UniXNU-Group/.unixnu-work/artifacts/task_8b0ae5e70b5f-r1-20270101-1339/archive-rebuilt/`
- 后续候选报告：`F:/other_project/UniXNU-Group/.unixnu-work/artifacts/task_fa14a9d21dae-r1-20270101-1422/REPORT.md`
