# 从设备列表到第一帧数据

先看 [CAN 离线示例](can_frames.jvav)。它不连接任何硬件，适合在 macOS、Linux 和 Windows 上了解报文格式。在仓库根目录编译运行。

```sh
build/mamba examples/devices/can_frames.jvav -o build/can-frames
build/can-frames
```

预期输出为

```text
ID 0x123, bytes: 3
t123301ABFF
```

第二行的 `t` 表示标准数据帧，`123` 是十六进制标识符，`3` 是数据字节数，`01 AB FF` 是载荷。线上记录以回车结束。

在编辑器里输入 `system_device.devices(`，选中 `camera` 后会填入 `.camera`。形参 `kind` 指定了枚举类型，所以这里也可以写完整的 `device_kind.camera`。

## 选一条设备访问路径

| 我想做什么 | 先看哪个程序 | 要准备什么 |
| --- | --- | --- |
| 看看摄像头数字 ID 对应谁 | [cameras.jvav](cameras.jvav) | 只查询元数据。在 macOS 上还会显示可用的 UID、型号 UID 和厂商 |
| 在 Linux 上等一帧 CAN 数据 | [can_receive.jvav](can_receive.jvav) | 已配置的虚拟接口 `vcan0`。只接收标准 ID `0x123`，最多等一秒 |
| 在 Mac 等桌面主机上接串口 CAN 适配器 | [serial_can.jvav](serial_can.jvav) | 主函数只列出串口。选定端口后调用 `receive_one(port)`。适配器应已配置好 CAN 位速率并进入 SLCAN 数据模式 |

串口波特率和 CAN 总线位速率是两个独立设置。当前串口接口支持经典 CAN。CAN FD 需要 Linux SocketCAN 和支持 FD 的接口。

## 其他设备怎么找

先导入 `std.device` 和所需的协议。例如，在 Linux 上查询 I²C 总线时导入 `std.device.i2c`，用 `i2c_buses()` 取得设备列表。选中一个 `system_device` 后调用 `open_i2c(address)`。这里需要外设手册里的七位地址，不带最低位的读写标记。

| 领域 | 导入 | 常用操作 |
| --- | --- | --- |
| 串口 | `std.device.serial` | `serial_ports()`、`port.open()` |
| CAN | `std.device.can` | `can_interfaces()`、`device.open_can()`、`bus.frames()` |
| GPIO | `std.device.gpio` | `gpio_chips()`、`device.open_gpio(offset)`，省略初始值时作为输入 |
| SPI | `std.device.spi` | `spi_devices()`、`device.open_spi(speed_hz)`、`transfer(output)` |
| USB | `std.device.usb` | `usb_devices()`、`device.claim_usb(number)`、`read_bulk`、`write_bulk` |
| HID | `std.device.hid` | `hid_devices()`、`device.open_hid()`、`read_report()` |
| 经典蓝牙 | `std.device.bluetooth` | `bluetooth_device.devices()` 枚举已配对设备，`peer.connect_rfcomm(service)` 按服务 UUID 连接。指定控制器时用 `adapter.connect_rfcomm(address, channel)` |
| MIDI | `std.device.midi` | 从 `midi_devices()` 选择端点，调用 `device.open_midi_input()` 或 `device.open_midi_output()`。用 `receive()` 和 `send(message)` 收发消息。Linux 可用 `open_midi()` 读写字节流 |
| 音频 | `std.device.audio` | `audio_inputs()`、`audio_outputs()`、`device.open_audio()` |
| 手柄 | `std.device.gamepad` | Linux 用 `device.open_gamepad().read_event()`，Windows 用 `device.controller_state()` |
| 磁盘 | `std.device.storage` | `disks()`、`device.geometry()`。已挂载卷的可用空间看 `std.io.storage` |
| GPU | `std.device.gpu` | Linux 下用 `device.usage()` 查询驱动提供的负载和显存计数，跨平台适配器信息看 `std.system.graphics` |

上述协议的原生读写主要面向 Linux。**能列出设备不代表可以打开它**。具体支持范围、单位和失败条件见[设备接口手册](../../src/stdlib/device/README.md)。例如，macOS 可以查询摄像头身份和音频采样率，尚未提供这里的原始图像和音频流采集接口。
