# usb-nvme-smart

**English** | [中文](#中文说明)

Read NVMe **Identify Controller** and **SMART / Health** data through a USB-NVMe bridge on macOS — no kext, no VM, **read-only**.

## Why this exists

On macOS, a USB-NVMe enclosure (UAS/BOT) shows up as a SCSI disk. There is no user-space SCSI pass-through for disk-type LUNs (`SCSITaskUserClient` does not attach to peripheral type 0), and `smartctl`'s Darwin backend has no SCSI/SAT support ("Darwin SCSI support is not yet implemented"). The old `OS-X-SAT-SMART-Driver` kext is SATA-only and unmaintained on Apple Silicon. So `smartctl`, DriveDx etc. cannot read NVMe SMART behind a USB bridge.

This tool captures the USB device in user space and talks UAS + JMicron's NVMe-over-SCSI vendor protocol directly.

## Supported

| Item | Details |
|---|---|
| Host OS | macOS. Tested on **macOS 27.2 (arm64, Apple Silicon)**. Intel Macs untested (same IOKit API). |
| Bridge | **JMicron JMS583** (USB 3.1 Gen2 → NVMe, `VID:PID = 152d:0583`) in UAS mode (alt setting 1, protocol 0x62). VID/PID are hard-coded. |
| Drive | Any NVMe SSD that answers Identify Controller (0x06, CNS=1) and Get Log Page SMART (0x02, LID=0x02). Tested with **Samsung SSD 960 EVO 1TB** (FW 3B7QCXE7). |
| Not supported | Other USB-NVMe chips (ASMedia ASM2362/ASM2364, Realtek RTL9210, …) unless they implement the same JMicron 0xA1 protocol (untested); USB-SATA (SAT) bridges; BOT-only operation (alt setting 0). |
| Requirements | root (USB device capture), [libusb](https://libusb.info/) (`brew install libusb`), Xcode Command Line Tools (clang, IOKit / CoreFoundation frameworks). |

## How it works

1. **Capture** — `libusb_open` on `152d:0583`, then `libusb_detach_kernel_driver` (capture mode; needs root or `com.apple.vm.device-access`). The kernel UAS driver loses the device and `/dev/diskN` disappears for the duration.
2. **Interface** — opened directly through IOUSBLib (`USBInterfaceOpenSeize`, `IOUSBInterfaceInterface800`), alternate setting 1 (UAS), then `CreateStreams(32)` on pipes 2/3/4 (status IN `0x82`, data-in `0x83`, data-out `0x04`). Asynchronous transfers run on a dedicated CFRunLoop thread.
3. **UAS** — Command IU (32 B) on pipe `0x01`, tag (1..31) == stream id. JMS583 emits no READ_READY/WRITE_READY IUs, so after the first timeout the data phase is driven directly: read/write data on the streamed data pipe, then read the STATUS/Sense IU (`0x03`) and check SCSI status.
4. **JMicron NVMe-over-SCSI** — 12-byte vendor CDB `0xA1`: `SETP` (512-byte parameter block with `'NVME'` signature `0x454d564e`, NVMe opcode, nsid, cdw10..cdw15) → `DMA IN` → `RESPONSE` (check signature, NVMe status = `reply[5] >> 17`).
5. **NVMe admin commands** — Identify Controller (`0x06`, CNS=1, 4096 B) and Get Log Page SMART / Health (`0x02`, LID=0x02, 512 B).

## Read-only guarantee

Only these two NVMe admin opcodes are ever issued, both with data-in direction. The tool never sends NVMe Write / Flush / Set Features / Format / Sanitize or SCSI WRITE commands. USB reset / re-enumerate is used only to hand the device back to the in-kernel driver after reading.

## Build

```bash
brew install libusb
make          # builds ./usbsmart and ./usbdiag
```

## Usage

```bash
sudo ./usbsmart                 # read Identify + SMART, then try to re-attach kernel driver
sudo ./usbsmart --no-reattach   # skip the in-process re-attach
sudo ./usbsmart -v              # verbose libusb logging
sudo ./usbdiag reattach         # if /dev/diskN hasn't come back after ~8 s
```

While running, the disk is in USB capture mode and `/dev/diskN` is absent; it reappears within a few seconds after re-attach. Don't unplug the enclosure during a run. If a run is interrupted, run `sudo ./usbdiag reattach` to bring the kernel driver back.

## Sample output

Read from a Samsung SSD 960 EVO 1TB in a JMS583 enclosure (serial masked):

```text
kernel_driver_active=1
capture(detach)=0 (LIBUSB_SUCCESS / LIBUSB_TRANSFER_COMPLETED)
=== NVMe Identify Controller ===
Model:            Samsung SSD 960 EVO 1TB
Serial Number:    <SN>
Firmware Rev:     3B7QCXE7
VID:              0x144d  SSVID: 0x144d
Warning Temp:      0 K (0 C)  Critical Temp: 0 K (0 C)
MDTS:              9 (max 512 x 4096 bytes)

=== NVMe SMART / Health Information ===
Critical Warning:       0x00
Temperature:            306 K (33 C)
Available Spare:        100% (threshold 10%)
Percentage Used:        5%
Data Units Read:        88123800 units (~45.12 TB)
Data Units Written:     116308789 units (~59.55 TB)
Host Read Commands:     731527772
Host Write Commands:    2267653035
Controller Busy Time:   3894 minutes
Power Cycles:           1616
Power On Hours:         6094 hours
Unsafe Shutdowns:       181
Media/Data Integrity:   0 errors
Error Log Entries:      2011
Warning Temp Time:      0 minutes
Critical Temp Time:     0 minutes
Temp Sensor 1:          306 K (33 C)
Temp Sensor 2:          329 K (56 C)
```

Notes on the sample: `Warning Temp / Critical Temp` are 0 because this drive leaves WCTEMP/CCTEMP unpopulated in Identify (normal for 960 EVO). `Error Log Entries` counts all historical error-log records; `Media/Data Integrity Errors` is 0, i.e. no media errors.

## Notes & limitations

- Hard-coded to JMicron JMS583 (`152d:0583`, alt setting 1). Porting to other bridges means implementing their own vendor CDB protocol (smartmontools' `scsinvme.cpp` has JMicron / ASMedia / Realtek definitions as reference).
- The first UAS status read waits ~4.5 s and times out on every run because the bridge sends no READ_READY/WRITE_READY IU; after that the tool goes straight to the data phase.
- Picky about timing: if the device is left in a bad state by an interrupted run, reset it with `usbdiag reattach` before retrying.
- NVMe 1.2 SMART log layout: bytes 6..31 reserved, counters start at offset 32 (16-byte little-endian each).
- Runs in the user's GUI session not required; works over SSH as long as the process runs as root.

## References

- smartmontools `lib/scsinvme.cpp` (`sntjmicron_device`) — JMicron NVMe-over-SCSI vendor CDB 0xA1 protocol
- Linux `drivers/usb/storage/uas.c`, `include/linux/usb/uas.h` — UAS IU layout and tag == stream id rule
- NVM Express spec — Identify Controller, SMART / Health Information log (LID 0x02)
- IOUSBLib `IOUSBInterfaceInterface800` — `CreateStreams`, `ReadStreamsPipeAsyncTO`, `WriteStreamsPipeAsyncTO`

## License

MIT — see [LICENSE](LICENSE).

---

# 中文说明

[English](#usb-nvme-smart) | **中文**

在 macOS 上通过 USB-NVMe 桥接器读取 NVMe 的 **Identify Controller** 与 **SMART / Health** 信息 —— **不需要 kext、不需要虚拟机、全程只读**。

## 为什么需要它

macOS 下 USB-NVMe 盒子（UAS/BOT）以 SCSI 磁盘形式出现。但 macOS 对磁盘类 LUN 没有用户态 SCSI pass-through API（`SCSITaskUserClient` 不会挂到 peripheral type 0 上），smartmontools 的 Darwin 后端也没有 SCSI/SAT 支持（"Darwin SCSI support is not yet implemented"），老的 `OS-X-SAT-SMART-Driver` kext 只支持 SATA 且在 Apple Silicon 上早已废弃。所以 `smartctl`、DriveDx 等都没法读 USB 桥后的 NVMe SMART。

本项目在用户态直接捕获 USB 设备，自己发 UAS + JMicron 的 NVMe-over-SCSI 私有协议命令。

## 支持范围

| 项目 | 说明 |
|---|---|
| 宿主系统 | macOS。实测 **macOS 27.2（arm64，Apple Silicon）**；Intel Mac 未测（IOKit API 相同）。 |
| 桥接芯片 | **JMicron JMS583**（USB 3.1 Gen2 → NVMe，`VID:PID = 152d:0583`），UAS 模式（alt setting 1，protocol 0x62）。VID/PID 写死在代码里。 |
| 硬盘 | 任何能应答 Identify Controller（0x06, CNS=1）和 Get Log Page SMART（0x02, LID=0x02）的 NVMe SSD。实测 **Samsung SSD 960 EVO 1TB**（固件 3B7QCXE7）。 |
| 不支持 | 其他 USB-NVMe 芯片（ASMedia ASM2362/ASM2364、Realtek RTL9210 等，除非实现同样的 JMicron 0xA1 协议，未验证）；USB-SATA（SAT）桥；仅 BOT 模式（alt setting 0）。 |
| 依赖 | root（USB 设备捕获）、[libusb](https://libusb.info/)（`brew install libusb`）、Xcode Command Line Tools（clang、IOKit / CoreFoundation 框架）。 |

## 工作原理

1. **捕获设备** —— 对 `152d:0583` 调用 `libusb_open`，再 `libusb_detach_kernel_driver`（capture 模式，需要 root 或 `com.apple.vm.device-access` 权限）。内核 UAS 驱动失去设备，期间 `/dev/diskN` 会暂时消失。
2. **打开接口** —— 用 IOUSBLib 直接打开（`USBInterfaceOpenSeize`，`IOUSBInterfaceInterface800`），切到 alt setting 1（UAS），对 pipe 2/3/4 调 `CreateStreams(32)`（status IN `0x82`、data-in `0x83`、data-out `0x04`）。异步传输跑在专用 CFRunLoop 线程上。
3. **UAS** —— Command IU（32 字节）走 pipe `0x01`，tag（1..31）== stream id。JMS583 不发送 READ_READY/WRITE_READY IU，首次等待超时后直接进入数据阶段：在带 stream 的数据管道读写数据，再读 STATUS/Sense IU（`0x03`）检查 SCSI 状态。
4. **JMicron NVMe-over-SCSI** —— 12 字节私有 CDB `0xA1`：`SETP`（512 字节参数块，签名 `'NVME'` = `0x454d564e`，含 NVMe opcode、nsid、cdw10..cdw15）→ `DMA IN` → `RESPONSE`（校验签名，NVMe 状态 = `reply[5] >> 17`）。
5. **NVMe 管理命令** —— 只发 Identify Controller（`0x06`，CNS=1，4096 字节）和 Get Log Page SMART/Health（`0x02`，LID=0x02，512 字节）。

## 只读保证

全程只发出上面两条 NVMe 管理命令，数据方向都是 IN。不会发任何 NVMe Write / Flush / Set Features / Format / Sanitize 或 SCSI WRITE 命令。USB 复位/重新枚举只用于读完后把设备交还给内核驱动。

## 构建

```bash
brew install libusb
make          # 生成 ./usbsmart 和 ./usbdiag
```

## 用法

```bash
sudo ./usbsmart                 # 读 Identify + SMART，然后尝试重新挂回内核驱动
sudo ./usbsmart --no-reattach   # 跳过进程内 re-attach
sudo ./usbsmart -v              # libusb 详细日志
sudo ./usbdiag reattach         # 若约 8 秒后 /dev/diskN 还没回来，手动恢复
```

运行时磁盘处于 USB capture 模式，`/dev/diskN` 暂时不在；reattach 后几秒内会恢复。运行期间不要拔掉盒子。如果运行被中断，执行 `sudo ./usbdiag reattach` 让内核驱动重新绑定。

## 样例输出

来自 JMS583 盒子里的 Samsung SSD 960 EVO 1TB（SN 已打码）：

```text
kernel_driver_active=1
capture(detach)=0 (LIBUSB_SUCCESS / LIBUSB_TRANSFER_COMPLETED)
=== NVMe Identify Controller ===
Model:            Samsung SSD 960 EVO 1TB
Serial Number:    <SN>
Firmware Rev:     3B7QCXE7
VID:              0x144d  SSVID: 0x144d
Warning Temp:      0 K (0 C)  Critical Temp: 0 K (0 C)
MDTS:              9 (max 512 x 4096 bytes)

=== NVMe SMART / Health Information ===
Critical Warning:       0x00
Temperature:            306 K (33 C)
Available Spare:        100% (threshold 10%)
Percentage Used:        5%
Data Units Read:        88123800 units (~45.12 TB)
Data Units Written:     116308789 units (~59.55 TB)
Host Read Commands:     731527772
Host Write Commands:    2267653035
Controller Busy Time:   3894 minutes
Power Cycles:           1616
Power On Hours:         6094 hours
Unsafe Shutdowns:       181
Media/Data Integrity:   0 errors
Error Log Entries:      2011
Warning Temp Time:      0 minutes
Critical Temp Time:     0 minutes
Temp Sensor 1:          306 K (33 C)
Temp Sensor 2:          329 K (56 C)
```

样例说明：`Warning Temp / Critical Temp` 为 0 是这块盘 Identify 里 WCTEMP/CCTEMP 没填（960 EVO 的正常表现）；`Error Log Entries` 是历史错误日志总条数，`Media/Data Integrity Errors` 为 0 表示没有介质错误。

## 注意与限制

- 写死 JMicron JMS583（`152d:0583`，alt setting 1）。适配其它桥需要实现各自的私有 CDB 协议（可参考 smartmontools `scsinvme.cpp` 里的 JMicron / ASMedia / Realtek 定义）。
- 每次运行第一次读状态流会等约 4.5 秒超时，因为该桥不发 READ_READY/WRITE_READY IU；之后工具直接进入数据阶段。
- 对时序比较敏感：如果上一次运行被中断导致设备状态异常，先执行 `usbdiag reattach` 复位再重试。
- NVMe 1.2 SMART 日志布局：字节 6..31 保留，计数器从偏移 32 开始（每个 16 字节小端）。
- 不依赖 GUI 会话；只要以 root 运行，SSH 下也能用。

## 参考

- smartmontools `lib/scsinvme.cpp`（`sntjmicron_device`）—— JMicron NVMe-over-SCSI 私有 CDB 0xA1 协议
- Linux `drivers/usb/storage/uas.c`、`include/linux/usb/uas.h` —— UAS IU 布局及 tag == stream id 规则
- NVM Express 规范 —— Identify Controller、SMART / Health Information log（LID 0x02）
- IOUSBLib `IOUSBInterfaceInterface800` —— `CreateStreams`、`ReadStreamsPipeAsyncTO`、`WriteStreamsPipeAsyncTO`

## 许可证

MIT，见 [LICENSE](LICENSE)。
