# 2027-01-01：首次加速度设备启动范围定位

一次临时启动复现了 HID 阶段 6 停留。首个加速度设备已经通过 attach，最后发布的调用编号为 104。无法从这些记录判断具体卡在哪个函数内部，也没有确认进入桌面。

## 输入与操作

- 设备仓库基线 `4da18c6b801b3cf102c670220abc1187253d346f`（`docs: record fixed-argument boot after vm limit restore` / 记录恢复虚拟内存限制后的固定参数启动），加本次 `package/PeridotSensorHid.cpp` 诊断改动，源文件 SHA-256 `110afa5c474bf29e8b612f8f2aabd46ee7faa10cb50997562009f2db5015e037`。只增加调用标记和状态输出，未增加延时。
- 16 KiB 预链接，missing=0，mapping_complete=true。内核 SHA-256 `e5ac9d33b4fb0a9d1c0ee7bc756eda919fc9869ca47ceb6800524804e8272a0c`。沿用 [fixedargs](20270101-defer-r2-fixedargs.md) 全部 998 字节参数，`vm_compression_limit=163840`、`fb-bgra=1`、`peridot-iris=1`、`peridot-sensor-hid=1` 各一次。原 Iris 附件 9 项，SHA-256 `8e5bce4d9db117c730f79b8070f1ba6fd769a59547dbaf7ecb2f98f43f55668f`。
- 镜像 128106496 字节，SHA-256 `36a4d6ee100754ebb045252ffed55fa5746efeaef12caf105f9b340dcf76c317`。检查 ramdisk 摘要及参数，诊断格式串位于镜像偏移 101878447。`python -B -u test.py boot` 通过 `scripts/peridot_fastboot.py` 核对产品和 bootloader，下载 2.998 秒，唯一一次 boot 得到 OKAY。约 178.71 秒回 bootloader，发出普通 reboot，约 215.24 秒确认 Android 已完成新启动。未刷写、改设置或使用摄像头，无补测。

## 持久记录与 COM3

启动前后均直接读取 unixnu 尾部 8192 个 4096 字节块。两个 SHLOG001 窗口可解析，启动编号从 438716622 变为 434429575。窗口 SHA-256 分别为 `820d3aa0bde972aa22a2bebb6d9ea618ca1d7533c6d1a98e147c80c2b87af3bb` 和 `6c6291d091803fca3671a3c763270629a76ba08d1be1bf79794291e4ba8d2b8c`。新窗口 79 槽，逐槽校验序号、时间递增及标签；同启动心跳 CRC 有效，seq=1027，156 秒，写错误 0。

| 槽号 | 相对秒 | 槽数 | stg / ld / pers | sub / call | as、gs、os、dm、prx、als 的 ok/open |
|---|---:|---:|---|---|---|
| 0 | 0 | 1 | 未见该行 | 未知 | 未知 |
| 1–2 | 2–4 | 2 | 2 / -1 / 0 | 0 / 0 | 均 0/0 |
| 3–78 | 6–156 | 76 | 6 / 0 / 1 | 16 / 104 | 均 0/0 |

COM3 只读，共 171575 字节。`com3.bin:543–546` 记录 27.969679 秒 `IOHIDResource=ok 0ms`，27.969681 秒进入设备创建。第 1285 行和 msgbuf 的末个内核时间均为 156.343389 秒。末槽 `latest.txt:173,181` 为 USB `ev=716 tx=171575 err=0` 和上述 HID 状态；第 171 行 `prepare calls=0`。串口打开及读取异常结束分别在采集器计时 31.62、185.96 秒，主机、内核和持久记录的时间起点不同。上轮 28.174776 秒输出中断未复现；本轮 HID 停留期间 USB 仍在输出。SpringBoard 进程记录不能证明桌面已显示。UEFI 未单独取证。

## 解释边界

`package/PeridotSensorHid.cpp:1512–1518` 先调用加速度设备，角色值为 0（第 567 行）。`spawnSensorDevice` 第 1326–1348 行中，`100 + 10 × 0 + 4` 在 attach 成功后、`dev->start(parent)` 前发布。范围涵盖调用前后至下一次标记，含 `PeridotSensorHid::start` 第 625–675 行的工作循环、命令门、缓冲区、事件源、属性和 `IOHIDDevice::start`。未观察到成功置位、下一角色或退出阶段 6。

字段分别采样，不能当作同步快照。仅接受至少四个相容连续槽、时间跨度超过 5 秒的稳定非零组合；单槽不能归因。此结果不能证明死锁、特定父类调用阻塞或 HID 导致桌面未显示。进一步区分需要在上述调用内部及返回处分别记录标记，本轮未实施。
