# USB display: descriptors, messages, and pixels

This is the quick map. See [USB command protocol](usb-command-protocol.md) for
field-by-field descriptor explanations.


## 1. Four things that are easy to mix up

- **USB descriptor:** Standard USB information sent when the cable is
  connected. It tells the computer what the device is and which endpoints
  exist.

- **Endpoint:** A numbered path used to move data after enumeration. OUT means
  computer to STM32. IN means STM32 to computer.

- **Our protocol message:** A byte layout we invented for display commands and
  responses. Examples: `SET_SCREEN_COLOR`, `RECT_RGB565`, and `ACK1`.

- **Framebuffer data:** The actual RGB565 pixels. One 800 x 480 frame is
  768,000 bytes.

`0x` is only the prefix used to write a hexadecimal number. For example,
`0x01` means hexadecimal 1. It is not the letter O followed by X.

### Software layers behind the USB connection

The short version is:

```text
main.c <-> USBX <-> HAL PCD <-> OTG_HS hardware <-> USB cable
```

The more exact version includes the bridge code and both ends:

```text
Host program
    <-> libusb
    <-> USB cable
    <-> OTG_HS hardware
    <-> HAL PCD
    <-> STM32 USBX device-controller driver
    <-> USBX
    <-> usb_display.c
    <-> main.c
    <-> back framebuffer / LTDC
    <-> LCD
```

- **OTG_HS hardware** is the USB controller inside the STM32.
- **HAL PCD** is ST's Peripheral Controller Driver for that hardware.
- **USBX** handles enumeration, descriptors, endpoints, and transfers.
- **usb_display.c** connects USBX to our command protocol and `main.c`.

## 2. How the USB pieces fit together

The descriptors form a hierarchy:

```text
DEVICE DESCRIPTOR
Describes the whole STM32 USB device.
VID = 0xCAFE, PID = 0x4010, USB = 2.00
        |
        +-- DEVICE QUALIFIER
        |   Describes how this high-speed-capable device behaves
        |   when operating at its other supported USB speed.
        |
        +-- CONFIGURATION DESCRIPTOR
            One selectable setup for the device.
            Configuration 1, bus-powered, up to 100 mA
                    |
                    +-- INTERFACE DESCRIPTOR
                        One function inside the configuration.
                        Interface 0 = our vendor-specific display function
                                |
                                +-- ENDPOINT DESCRIPTOR 0x01 OUT
                                |   Computer sends commands and pixels
                                |
                                +-- ENDPOINT DESCRIPTOR 0x81 IN
                                    STM32 returns ACK1 responses
```

An **interface** groups the endpoints belonging to one device function. Our
device currently has one function, so it has one interface. The host program
claims interface 0 before using its two endpoints.

The endpoint descriptor's maximum packet size is not the maximum size of an
entire transfer. It is the maximum amount carried by one low-level USB packet.
USB splits our 768,000-byte framebuffer transfer into many packets.

### Reading the Bulk OUT endpoint descriptor

```text
Raw bytes:

  07    05    01    02    00 02    00
  |     |     |     |       |      |
  |     |     |     |       |      +-- Polling interval (unused for bulk)
  |     |     |     |       +--------- Max packet: 0x0200 = 512 bytes
  |     |     |     +----------------- Transfer type: bulk
  |     |     +----------------------- Endpoint address: 0x01 OUT
  |     +----------------------------- Descriptor type 5: endpoint
  +----------------------------------- Descriptor length: 7 bytes
```

The first byte, `0x07`, does **not** mean endpoint 7. It says this descriptor
contains seven bytes. The second byte, `0x05`, identifies the record as an
endpoint descriptor. The third byte, `0x01`, is the actual endpoint address.

The IN descriptor has the same format, but its address is `0x81`:

```text
0x81 = 0x80 direction bit + endpoint number 1
       IN to computer       endpoint 1
```

## 3. Complete order of events

```text
 Mac / Pi host                                          STM32
      |                                                    |
      |------------- USB cable connected ----------------->|
      |                                                    |
      |---- GET device descriptor ------------------------>|
      |<--- VID 0xCAFE, PID 0x4010, USB 2.00 --------------|
      |                                                    |
      |---- GET qualifier/configuration descriptors ------>|
      |<--- Configuration 1 -------------------------------|
      |     Interface 0                                    |
      |     Bulk OUT 0x01 + Bulk IN 0x81                   |
      |                                                    |
      |---- Select configuration 1 ----------------------->|
      |                                                    |
      | libusb opens CAFE:4010 and claims interface 0      |
      |                                                    |
      |==== Normal display communication begins ===========|
      |                                                    |
      |---- 20-byte command through endpoint 0x01 OUT ---->|
      |                                                    | Check length
      |                                                    | Check DSP1
      |                                                    | Check version 1
      |                                                    | Parse command
      |                                                    |
      | For FRAME_RGB565 only:                             |
      |---- 768,000 RGB565 bytes through 0x01 OUT -------->|
      | For RECT_RGB565 only:                              |
      |---- width x height x 2 packed RGB565 bytes ------->|
      |                                                    | Fill back buffer
      |                                                    | Page-flip at vblank
      |                                                    |
      |<--- 8-byte ACK1 response through 0x81 IN ---------|
      |                                                    |
      | Host may now send the next command/frame           |
```

The host waits for the response before sending the next command or frame.


## 4. USB identity we chose

| Setting | Value |
|---|---|
| USB version | 2.00 |
| Development VID | `0xCAFE` |
| Product ID | `0x4010` |
| Device release | 1.00 |
| Configuration | 1 |
| Power | Bus-powered, up to 100 mA |
| Interface | 0, alternate setting 0 |
| Interface class | `0xFF` (vendor-specific) |
| Interface endpoints | 2 |
| String 1 / manufacturer | `Open Display` |
| String 2 / product | `STM32 USB Display` |
| String 3 / serial | `0001` |
| Endpoint `0x01` OUT | Computer to STM32 commands and pixels |
| Endpoint `0x81` IN | STM32 to computer responses |
| Endpoint type | Bulk |
| High-speed maximum packet | 512 bytes |
| Full-speed maximum packet | 64 bytes |

## 5. Raw high-speed descriptor bytes

### Device descriptor — 18 bytes

```text
  12 01 00 02 00 00 00 40 FE CA 10 40 00 01 01 02 03 01

  [12] [01] [00 02] [00]  [00] [00]  [40] [FE CA] [10 40]
   len  type  USB 2   class sub  proto  EP0    VID     PID

  [00 01] [01]  [02]   [03]   [01]
  release  maker product serial configs
```

### Device qualifier — 10 bytes

```text
  0A 06 00 02 00 00 00 40 01 00

  [0A] [06] [00 02] [00]  [00] [00]  [40] [01]    [00]
   len  type  USB 2   class sub  proto  EP0  configs reserved
```

- Class, subclass, and protocol are all `00`. This means the device does not
  declare one class or protocol for the whole device. Each interface describes
  its own class instead. Our interface later declares vendor-specific class
  `FF`.
- `proto` is the device-level protocol code. Its value is `00` because there
  is no standard device-level protocol for the host to follow.
- `EP0` means endpoint 0, the mandatory control endpoint used during
  enumeration. It is separate from our bulk endpoints `0x01` and `0x81`.
- `40` is hexadecimal `0x40`, which equals 64 in decimal. It says endpoint 0
  supports control packets up to 64 bytes.
- `configs` is `01` because the device offers one configuration at its other
  supported USB speed.
- The final byte is reserved by the USB specification. Reserved means it has
  no defined use yet, so it must be `00`.

The qualifier is not a note for developers. It is real data that a computer
can request from a USB 2.0 device capable of both full speed and high speed.
It describes what the device-level fields would look like at the other speed.
The computer reads it; it is not displayed to a person during normal use.

### Configuration — 9 bytes

It is 32 bytes when its interface and endpoint children are included.

```text
  09 02 20 00 01 01 00 80 32

  [09] [02] [20 00] [01]       [01]       [00] [80]       [32]
   len  type  total   interfaces config no. name attributes max power
```

- `20 00` means all configuration, interface, and endpoint descriptors use
  32 bytes in total.
- `80` means the device is bus-powered.
- `32` means 50 units of 2 mA, so the device requests up to 100 mA.

### Interface 0 — 9 bytes

This is the vendor-specific interface with two endpoints.

```text
  09 04 00 00 02 FF 00 00 00

  [09] [04] [00]      [00] [02]      [FF]  [00] [00]  [00]
   len  type interface alt  endpoints class sub  proto name
```

- Interface number `00` is the interface claimed by the host program.
- Class `FF` means our firmware and host program define the protocol.
- Name `00` means this interface does not have its own string description.

### Bulk OUT endpoint `0x01` — 7 bytes

It supports a maximum packet size of 512 bytes at high speed.

```text
  07 05 01 02 00 02 00

  [07] [05] [01]    [02] [00 02]    [00]
   len  type address bulk max packet interval
```

- Address `01` means endpoint 1, OUT from the computer to the STM32.
- `00 02` is little-endian `0x0200`, or 512 bytes per high-speed packet.

### Bulk IN endpoint `0x81` — 7 bytes

It supports a maximum packet size of 512 bytes at high speed.

```text
  07 05 81 02 00 02 00

  [07] [05] [81]    [02] [00 02]    [00]
   len  type address bulk max packet interval
```

- Address `81` means endpoint 1 with its IN direction bit set.
- `00 02` is little-endian `0x0200`, or 512 bytes per high-speed packet.

At full speed, the endpoint packet-size bytes change from:

```text
  00 02  -> 0x0200 -> 512 bytes
  40 00  -> 0x0040 ->  64 bytes
```


## 6. Our 20-byte command message

Byte offsets:

```text
  +-------+-----+-----+---+---+---+-----+-------+-------+---------+---------+-------+
  |  0-3  |  4  |  5  | 6 | 7 | 8 |  9  | 10-11 | 12-13 |  14-15  |  16-17  | 18-19 |
  +-------+-----+-----+---+---+---+-----+-------+-------+---------+---------+-------+
  | DSP1  | ver | cmd | R | G | B | rsv |   X   |   Y   |  width  | height  |  rsv  |
  +-------+-----+-----+---+---+---+-----+-------+-------+---------+---------+-------+
    4 B     1 B   1 B  1 B each   1 B    2 B     2 B      2 B       2 B      2 B
```

| Field | Value |
|---|---|
| Magic | `DSP1`—our display-message signature |
| Protocol version | 1 |
| Integer order | Little-endian: low byte first |
| Total size | Exactly 20 bytes |

### Command values

- `cmd = 1`: `SET_SCREEN_COLOR` uses R, G, and B.

- `cmd = 2`: `DRAW_RECTANGLE` uses R, G, B, X, Y, width, and height.

- `cmd = 3`: `FRAME_RGB565` uses width 800 and height 480. The 20-byte
  command is followed by 768,000 pixel bytes.

- `cmd = 4`: `RECT_RGB565` uses X, Y, width, and height. The command is
  followed by `width x height x 2` packed pixel bytes.

The magic and version are checked first. They are not copied into
usb_display_command_t because that struct holds only the validated display
operation that main() needs.


## 7. `FRAME_RGB565` payload

```text
800 pixels x 480 rows x 2 bytes per RGB565 pixel = 768,000 bytes

  +---------+---------+---------+-----+-------------------+
  | pixel 0 | pixel 1 | pixel 2 | ... | pixel 383,999     |
  +---------+---------+---------+-----+-------------------+
     2 B       2 B       2 B                 2 B
```

Pixels are row-major:

```text
top-left -> move right across row 0 -> row 1 -> ... -> bottom-right
```

Each RGB565 pixel is also sent low byte first.

The 768,000-byte libusb transfer is NOT one low-level USB packet. The USB
stacks and controllers split it into many packets of at most 512 bytes at
high speed, or 64 bytes at full speed.

### `RECT_RGB565` payload

Only the selected rows are sent. They are packed without the rest of each
800-pixel framebuffer row:

```text
width pixels x height rows x 2 bytes per RGB565 pixel

rectangle row 0 -> rectangle row 1 -> ... -> final rectangle row
```


## 8. Our 8-byte response message

```text
  +-------+---------+--------+----------+
  |  0-3  |    4    |   5    |   6-7    |
  +-------+---------+--------+----------+
  | ACK1  | command | status | reserved |
  +-------+---------+--------+----------+
     4 B      1 B      1 B       2 B
```

### Status values

| Status | Meaning |
|---:|---|
| 0 | OK |
| 1 | Bad 20-byte command packet, magic, or version |
| 2 | Unknown command |
| 3 | Invalid rectangle |
| 4 | Invalid frame dimensions or frame length |

The STM32 sends OK only after it has applied the command and completed the
page flip.


## 9. What changes the framebuffer

### `SET_SCREEN_COLOR`

```text
  20-byte command -> fill entire back buffer -> page flip -> ACK
```

### `DRAW_RECTANGLE`

```text
  20-byte command -> draw requested rectangle in back buffer
                  -> page flip -> ACK
```

### `FRAME_RGB565`

```text
  20-byte command -> receive USB packets into back buffer
                  -> continue until all 768,000 bytes arrive
                  -> page flip -> ACK
```

### `RECT_RGB565`

```text
  20-byte command -> receive packed rectangle pixels in small chunks
                  -> place each row in the back framebuffer
                  -> page flip -> synchronize that rectangle -> ACK
```

After every page flip, the STM32 copies the changed area from the new front
buffer into the new back buffer. Both buffers therefore start the next update
with the same image.
