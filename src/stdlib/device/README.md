# Device guide

Import `std.device` to find devices. Import a protocol beside it to operate on a selected `system_device`. A snapshot carries an OS identifier, a display name and an optional path. It owns no open handles. Identifiers can change after unplugging a device. Keep the open object alive for as long as you need the connection.

```jvav
import std.device
import std.collections
import std.io

fun show(kind: device_kind) {
    for (device in system_device.devices(kind)) {
        println(device.id, "  ", device.name, "  ", device.path ?: "(no device node)")
    }
}
```

Use `system_device.watch(kind)` once, then call `poll()` on the same watcher between snapshots. Each poll returns attachment and removal events since the last snapshot. Events that start and end between polls can go unseen. Existing entry points such as `camera.cameras()`, `serial_port.ports()`, `usb_device.devices()` and `gamepad.controllers()` remain in `std.device`.

Call `d.properties()` when you need bus identifiers, manufacturer, product, revision, driver or location. USB and HID devices may also expose class or usage fields. A missing descriptor is null. Interpret numeric IDs within their native bus. Device IDs can be reused after removal.

`port.open()` and `open_serial(path)` default to 115200 baud, eight data bits, no parity, one stop bit and no flow control. For a different framing use `port.open(serial_options(baud_rate: 9600, data_bits: 7, parity: serial_parity.even, flow_control: serial_flow_control.rts_cts))`. Availability of mark and space parity, one and a half stop bits, hardware flow control and RS-485 depends on the OS and driver.

`disk.geometry()` distinguishes the reported sector size from the physical sector size when available. Alignment, transfer limits and discard granularity are byte counts. A missing queueing, write-cache or TRIM indicator means the driver did not provide an answer.

## Start without hardware

From the repository root, build and run the [offline example](../../../examples/devices/can_frames.jvav).

```sh
build/mamba examples/devices/can_frames.jvav -o build/can-frames
build/can-frames
```

The line `t123301ABFF` contains a standard identifier `123` in hexadecimal, a length of 3, then the three data bytes `01 AB FF`. The serial protocol terminates the line with a carriage return.

```jvav
import std.device.can

fun round_trip(): string {
    val frame = parse_slcan("t123301ABFF\r")
    return can_frame.decode(frame.encode()).to_slcan()
}
```

## CAN

* [Linux SocketCAN receiver](../../../examples/devices/can_receive.jvav) reads at most one matching frame on an existing virtual `vcan0` interface. Configure the interface and bitrate separately. Use `can_interfaces()` to enumerate interfaces. Their paths are null because the host identifies them by name.
* [Serial CAN example](../../../examples/devices/serial_can.jvav) lists serial ports. Select a port connected to a compatible SLCAN adapter already in data mode. `serial_can.open(port, baud_rate: 115200)` sets the host UART rate. Set the CAN bitrate and open the CAN channel on the adapter separately. This transport handles Classical CAN only. An acknowledgement from the adapter is separate from successful transmission to the serial driver.

The following Linux example reads at most ten matching frames. It can wait indefinitely if traffic stops. For a bounded wait use `bus.readable(timeout_ms: 1000)` with a single reader, as in the receiver example.

```jvav
import std.device.can
import std.collections
import std.collections.sequence
import std.io

fun monitor() {
    val bus = can_bus.open("vcan0", fd: true)
    for (frame in bus.frames().filter { it.id == 0x123 }.take(10)) {
        println(frame.id, "  ", frame.data.length)
    }
}
```

Use `bus.set_filters(filters)` for kernel filtering. Each `can_filter(id, mask, extended)` compares the masked ID and the frame format. Passing an empty vector disables reception. `bus.accept_all()` restores the default. Iterators consume the same queue. For a single frame use `bus.receive()`.

To submit a data frame on a configured virtual interface, create the payload and pass it to `send`. The constructor copies it.

```jvav
import std.device.can

fun send_example(bus: can_bus) {
    val payload = byte[](2)
    payload[0] = 0x12
    payload[1] = 0x34
    bus.send(can_frame(0x123, payload))
}
```

Standard IDs use 11 bits. Set `extended: true` for 29 bits. Classical frames carry 0–8 bytes. To request a Classical remote frame, use an empty payload and `requested_length: 2`. FD frames accept 0–8, 12, 16, 20, 24, 32, 48 or 64 bytes and require `fd: true` on both the bus and frame. Use `bitrate_switch: true` only on an FD frame. `error_passive` exposes its ESI bit. SocketCAN error notification frames are outside this API.

## From discovery to an operation

In the examples below, `d` is a selected snapshot of the indicated kind. Import the corresponding module alongside `std.device`. The table describes the new operations. Device discovery has its own [platform matrix](../README.md#host-capabilities-and-limits).

| Import | Selected kind and example | Host and limits |
| --- | --- | --- |
| [`std.device.serial`](serial.jvav) | `serial_ports()`, `open_serial(path, baud_rate: 115200)` | macOS lists both `cu.*` and `tty.*` paths, which can represent the same port. Linux recognizes device-backed TTYs through sysfs and common serial names without sysfs. Windows lists COM ports. Raw 8N1 by default. Request RS-485 only on a supporting Linux driver. |
| [`std.device.can`](can.jvav) | `can` → `d.open_can(fd: true)` | Linux SocketCAN. [SLCAN](slcan.jvav) works over desktop serial streams. |
| [`std.device.gpio`](gpio.jvav) | `gpio` → `d.open_gpio(offset: 4).read()` | Linux GPIO v2. Omit initial for input. Pass `initial: false` for an initially low output. Retain the line while using it. |
| [`std.device.i2c`](i2c.jvav) | `i2c` → `d.open_i2c(0x40).transfer(command, 2)` | Linux i2c-dev, 7-bit addresses 0x08–0x77, combined write/read and repeated START. Each side supports up to 8192 bytes. |
| [`std.device.spi`](spi.jvav) | `spi` → `d.open_spi(1000000, mode: 0).transfer(output)` | Linux spidev, 8-bit words, modes 0–3. The node selects the chip. |
| [`std.device.usb`](usb.jvav) | `usb` → `d.claim_usb(0).read_bulk(0x81, buffer)` | Linux usbfs, macOS IOUSBHost and Windows WinUSB. Windows requires a WinUSB driver binding and a registered interface GUID. Select an unclaimed interface and one of its endpoints. Calls return the actual byte count. |
| [`std.device.hid`](hid.jvav) | `hid` → `d.open_hid().read_report()` | Linux hidraw, macOS IOHID and Windows HID. Enable `writable` for output. Pass the report ID separately to `write_report`. Windows pads the payload to the output report size. |
| [`std.device.bluetooth`](bluetooth.jvav) | `bluetooth` → `d.connect_rfcomm(peer, channel)` | Use a known address and channel 1–30 or a service UUID. For host routing, choose a peer from `bluetooth_device.devices()` and call `peer.connect_rfcomm(service)`. |
| [`std.device.midi`](midi.jvav) | `midi` → `d.open_midi_input().receive()` | MIDI 1.0 messages on Core MIDI, Linux raw MIDI and WinMM. Use `d.open_midi_output().send(message)` for immediate output. |
| [`std.device.gamepad`](gamepad.jvav) | `gamepad` → `d.open_gamepad().read_event()` | Linux joystick events. macOS HID and Windows WinMM emit initial state and then changes sampled while reading. Short presses between samples can be missed. Windows also exposes [a snapshot including POV](gamepad_windows.jvav). |
| [`std.device.camera`](camera.jvav) | `camera` → `d.open_camera().read_frame()` | Linux V4L2 single-plane read, macOS CoreMediaIO pixel buffers and Windows Media Foundation video samples. On Windows keep the capture on the thread that opened it through final release. On macOS [camera_info()](camera_darwin.jvav) only queries metadata. |
| [`std.device.audio`](audio.jvav) | `audio_input` or `audio_output` → `d.open_audio(sample_rate: 48000, channels: 2)` | Linux ALSA with libasound.so.2, macOS Audio Queue Services and Windows WinMM. Signed 16-bit little-endian interleaved samples. Reads and writes return frame counts. Call `drain()` to finish playback. On macOS [sample_rate_hz()](audio_darwin.jvav) queries the nominal rate. |
| [`std.device.storage`](storage.jvav) | `disk` → `d.geometry()` | Linux block ioctls, macOS IOMedia and Windows disk geometry. Capacity and block size are in bytes. macOS reports the preferred block size. For mounted filesystems use `std.io.storage` and `volume.volumes()`. |
| [`std.device.gpu`](gpu_linux.jvav) | `gpu` → `d.usage()` | Linux-only driver counters. Missing counters are null. For adapter information across platforms use `std.system.graphics` and `gpu.adapters()`. Call `adapter.statistics()` for current counters. |

A Linux-only operation exposed on another desktop raises `device_error.unsupported`. Passing a different kind of device raises `device_error.invalid_argument`. A matching kind still needs the right driver, OS permissions and a valid endpoint. Re-query after removal. Consult the device documentation for pin assignments, transfer sizes, command bytes and endpoint addresses before writing.

Bluetooth Classic uses IOBluetooth, BlueZ or Winsock. Peer enumeration reads paired records without starting discovery. Linux uses the system bus through libsystemd for enumeration and libbluetooth for service lookup. Explicit adapter selection can be unavailable, including on a Mac with multiple controllers. Use and release a Mac channel on the opening thread. A paired peer can be offline or lack the requested service.

Keep the MIDI port open across messages. Use a single reader. The timestamp is monotonic time at message assembly. The status byte is included even under running status. The native callback queue is bounded. Reopen after a queue overflow (`read_failed`). Linux also offers `d.open_midi()` for raw bytes. Keep one `midi_decoder` per raw stream and call `push` for each byte in order.

Serial, RFCOMM and raw MIDI stream calls return `device_transfer`. Check `error` and use only the first `bytes` bytes. A short write can leave a prefix already accepted by the driver. Retry only the remaining bytes. The classes holding handles release them when the last reference is dropped.

## Native media

Camera, audio and input operations are experimental. Opening a camera or microphone can trigger a system permission request. Supply the privacy declarations required by the host. Serialize operations on a stream. The latency hint is used for ALSA configuration. The other backends use the requested buffer length and host scheduling.

`current_format()` reports the native format code, dimensions and byte stride. A zero stride or size means the driver did not provide it. On macOS this can wait for the next image, which stays queued for `read_frame()`. Planes are concatenated in native order with row padding preserved. The stride refers to the first plane. Windows returns a contiguous native sample. A compressed frame can vary in length. Check the returned array size before interpreting it.

## Resource limits

- `midi_decoder(max_message_bytes: 65536)` grows its buffer on demand. The minimum is three bytes, including status. A SysEx message includes both delimiters. Overflow resets the decoder.
- `read_report(capacity: 4096, max_read_bytes: 67108864)` and `read_frame(max_read_bytes: 67108864)` check the requested or actual size before allocating the returned byte array. A driver may already hold a larger native buffer.
- `open_audio(channels: 2, max_channels: 256)` bounds the requested PCM channel count. The driver must support the format.

Zero capacity, zero channels or a request over budget raises `device_error.invalid_argument`. Changing these values does not add support for a device backend on another platform.
