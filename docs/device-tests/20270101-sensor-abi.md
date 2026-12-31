# 2027-01-01：加速度计 HID 启动恢复

一次临时启动后，持久 BootLog 连续 76 槽出现 `acc=10` 且 `as` 第一位为 1，满足启动判据。[上轮](20270101-acc-start.md)同一段为 `acc=6 as=0/0 stg=6 sub=16 call=104`。本次未验证实际采样、数值或应用接收。

## 输入与操作

在 `e89f6d39e26009eac1e1f7a6be4dacbf946fb200`（记录首个加速度计启动标记并定位到父类调用前后区间）上仅加入已审 `sensor-abi.patch`，SHA-256 `f2100f2b852b1c739271ce0eac70fd8e5367e5f6c692c9e79f4964c77ee6f4be`。`kits/XnuPrelink/fileset_segmented.py` 将原触摸表使用的供体认证信息同时用于传感器表。审查确认传感器 35 项区分值变化，目标及触摸表不变。旧 COM3 不能证明执行到槽 168；本轮无法单独归因到某一槽。

直接使用已审 RAM 镜像，128106496 字节，SHA-256 `80798da40c220877626c20419858b61e2cf8e13c88075b745c9936c824aa6978`。与 fixedargs 参数逐字一致，998 字节，`vm_compression_limit=163840`、`peridot-iris=1`、`peridot-sensor-hid=1` 各一次。16 KiB 页，missing=0，mapping_complete=true，保留原 46 个占位引用；仅用于临时诊断。

取得全局互斥，核唯一 ADB 设备 cbaedb69、唯一 Fastboot 接口、序列号、peridot 产品和 bootloader 模式。下载 2.994 秒，一次 boot 返回 OKAY。约 178.56 秒回到 bootloader，普通 reboot 后约 214.97 秒确认 Android 新启动完成。未重编、刷写、改设置、使用摄像头或复测。

## 实测

启动前后分别读取 unixnu 尾部 32 MiB；窗口编号 435442549 → 433936883，SHA-256 `cf8b32da9e521b971c3529699646d8d61543b036ad82da002febc1dd149ee14b` → `01471bd3ddb0007058cc72b387e7fb518bbf7c300d91c506a4b1af4e12dea545`。79 槽序号连续、时间递增、标签一致，心跳 seq=1027，156 秒，写错误 0。

|槽号|秒|槽数|stg / sub / call|acc|as|
|---|---|---:|---|---|---|
|0|0|1|无完整行|未知|未知|
|1–2|2–4|2|2 / 0 / 0|0|0/0|
|3–9|6–18|7|10 / 18 / 0|10|1/0|
|10–78|20–156|69|10 / 18 / 0|10|1/1|

`package/PeridotSensorHid.cpp:1373–1379,1548` 中加速度计 start 成功返回后写 10 并置成功位。第二位取自 `queryEventDriverOpen()`（1154 行），不能证明有样本。末槽 `latest.txt:119`。`com3.bin:546–561,613–615` 记录开始创建、接口打开及 27.937477 秒 devices as=1，随后 sub=18。COM3 共 324009 字节，末条时间 178.688813 秒。采集计时 31.47 秒打开、185.80 秒 Read 报 IOException 后关闭，未重开。各计时起点不同。新窗口及串口未见明确内核 panic；串口有 gPanicBase 初始化提示及 DumpPanic 进程名。未单独取证 UEFI 或桌面状态。

证据：`F:/other_project/UniXNU-Group/.unixnu-work/artifacts/task_af7f16091c26-r1-dc56b353/` 下的 `boot.log`、`slots.log`、`panic.log` 及 `capture/`。无模拟数据。
