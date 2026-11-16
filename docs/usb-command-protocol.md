# Minimal USB command protocol

This milestone uses one vendor-specific USB interface:

- Interface number: `0`
- Bulk OUT endpoint: `0x01` (Linux to STM32)
- Bulk IN endpoint: `0x81` (STM32 to Linux)
- Development VID/PID: `CAFE:4010`

The VID/PID is only for local development and must be replaced before the
device is distributed.

## USB descriptor bytes

These descriptors introduce the device to the computer during USB
enumeration. They are handled before our display commands begin.

`UCHAR` is USBX's name for an unsigned 8-bit byte here. These arrays contain
raw bytes, not text characters. Multi-byte USB values are stored in
little-endian order: the low byte comes first.

The tables below describe the high-speed framework in `usb_display.c`.

### Device descriptor

This 18-byte descriptor identifies the complete USB device.

| Bytes | Meaning |
|---|---|
| `0x12` | This descriptor is 18 bytes long |
| `0x01` | Descriptor type 1: device |
| `0x00, 0x02` | USB version 2.00 (`0x0200`) |
| `0x00` | Device class is specified by its interface |
| `0x00` | Device subclass |
| `0x00` | Device protocol |
| `0x40` | Control endpoint 0 supports 64-byte packets |
| `0xFE, 0xCA` | Development vendor ID `0xCAFE` |
| `0x10, 0x40` | Product ID `0x4010` |
| `0x00, 0x01` | Device release version 1.00 |
| `0x01` | Manufacturer name is string 1 |
| `0x02` | Product name is string 2 |
| `0x03` | Serial number is string 3 |
| `0x01` | The device has one configuration |

The code splits the vendor ID into the low and high bytes like this:

```c
(UCHAR)(DISPLAY_USB_VENDOR_ID & 0xFFU),
(UCHAR)(DISPLAY_USB_VENDOR_ID >> 8U),
```

For `0xCAFE`, that produces `0xFE, 0xCA` because USB places the low byte
first. The string numbers refer to the later `string_framework` array.

### Device qualifier descriptor

This tells the computer how this high-speed-capable device behaves at its
other supported speed.

| Bytes | Meaning |
|---|---|
| `0x0A` | This descriptor is 10 bytes long |
| `0x06` | Descriptor type 6: device qualifier |
| `0x00, 0x02` | USB version 2.00 |
| `0x00, 0x00, 0x00` | Class, subclass, and protocol |
| `0x40` | Control endpoint 0 supports 64-byte packets |
| `0x01` | The device has one configuration |
| `0x00` | Reserved |

USBX receives both a high-speed framework and a full-speed framework. It uses
the one matching the speed negotiated with the computer.

### Configuration descriptor

This starts the description of the device's one usable configuration.

| Bytes | Meaning |
|---|---|
| `0x09` | This descriptor is 9 bytes long |
| `0x02` | Descriptor type 2: configuration |
| `0x20, 0x00` | This configuration and its children total 32 bytes |
| `0x01` | The configuration has one interface |
| `0x01` | Configuration number 1 |
| `0x00` | No configuration-name string |
| `0x80` | Bus-powered configuration |
| `0x32` | Requests up to 100 mA from USB |

The 32-byte total is `9 + 9 + 7 + 7`: one configuration descriptor, one
interface descriptor, and two endpoint descriptors.

### Interface descriptor

This describes the interface used by our display protocol.

| Bytes | Meaning |
|---|---|
| `0x09` | This descriptor is 9 bytes long |
| `0x04` | Descriptor type 4: interface |
| `0x00` | Interface number 0 |
| `0x00` | Alternate setting 0 |
| `0x02` | This interface has two endpoints |
| `0xFF` | Vendor-specific USB class |
| `0x00` | No subclass |
| `0x00` | No standard protocol |
| `0x00` | No interface-name string |

Vendor-specific means that this is not a standard keyboard, storage, or other
USB class. Our STM32 firmware and host program decide what the transferred
bytes mean.

### Bulk OUT endpoint descriptor

This endpoint carries commands and framebuffer bytes from the computer to the
STM32.

| Bytes | Meaning |
|---|---|
| `0x07` | This descriptor is 7 bytes long |
| `0x05` | Descriptor type 5: endpoint |
| `0x01` | OUT endpoint 1 |
| `0x02` | Bulk-transfer endpoint |
| `0x00, 0x02` | Maximum packet size is 512 bytes at high speed |
| `0x00` | Polling interval; unused for bulk transfers |

### Bulk IN endpoint descriptor

This endpoint carries acknowledgements from the STM32 back to the computer.

| Bytes | Meaning |
|---|---|
| `0x07` | This descriptor is 7 bytes long |
| `0x05` | Descriptor type 5: endpoint |
| `0x81` | IN endpoint 1 |
| `0x02` | Bulk-transfer endpoint |
| `0x00, 0x02` | Maximum packet size is 512 bytes at high speed |
| `0x00` | Polling interval; unused for bulk transfers |

Endpoint direction is named from the computer's point of view: OUT goes from
the computer to the STM32, while IN comes back to the computer. Bit `0x80` in
the endpoint address selects IN, which is why endpoint 1 becomes `0x81`.

At full speed, the two bulk endpoints use 64-byte packets instead. The
full-speed framework therefore stores the packet size as `0x40, 0x00`.

## Command packet

Every command is exactly 20 bytes and uses little-endian integer fields.

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | Magic: `DSP1` |
| 4 | 1 | Protocol version: `1` |
| 5 | 1 | Command |
| 6 | 1 | Red |
| 7 | 1 | Green |
| 8 | 1 | Blue |
| 9 | 1 | Reserved |
| 10 | 2 | X |
| 12 | 2 | Y |
| 14 | 2 | Width |
| 16 | 2 | Height |
| 18 | 2 | Reserved |

Commands:

- `1`: `SET_SCREEN_COLOR(red, green, blue)`
- `2`: `DRAW_RECTANGLE(x, y, width, height, red, green, blue)`
- `3`: `FRAME_RGB565`, followed by exactly 768,000 payload bytes
- `4`: `RECT_RGB565`, followed by packed RGB565 rectangle pixels

For `FRAME_RGB565`, width must be 800 and height must be 480. The payload is
one row-major RGB565 framebuffer. Each 16-bit pixel is sent least-significant
byte first. The USB hardware receives packets of at most 512 bytes at high
speed while USBX assembles the transfer in the back framebuffer. The STM32
page-flips at vertical blanking and then returns a response.

For `RECT_RGB565`, X, Y, width, and height select one valid rectangle inside
the 800x480 display. Its payload contains exactly `width * height * 2` bytes.
The rows are packed together without the unused pixels from the full-frame
stride. The STM32 writes those rows into the back buffer, page-flips, copies
the same rectangle into the other buffer, and then returns a response.

## Response packet

The STM32 returns exactly 8 bytes after handling each command.

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | Magic: `ACK1` |
| 4 | 1 | Command being acknowledged |
| 5 | 1 | Status |
| 6 | 2 | Reserved |

Statuses:

- `0`: command applied
- `1`: malformed packet
- `2`: unknown command
- `3`: rectangle is outside the 800x480 framebuffer
- `4`: frame dimensions or payload length are incorrect

Only one update is handled at a time. A disconnect discards an incomplete
update and restores the hidden back buffer from the visible front buffer.
Each update sends either one full frame or one rectangle, followed by an
acknowledgement. There are no application-level CRCs, sequence numbers,
compression, multi-rectangle streams, or multiple queued frames.
