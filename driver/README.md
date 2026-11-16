# STM32 USB DRM driver

This kernel module turns the STM32 display firmware into one fixed DRM/KMS
display for a Raspberry Pi:

- USB device `cafe:4010`
- one connected USB connector
- one 800x480 display mode
- one primary plane supporting XRGB8888 and RGB565
- GEM/shmem dumb buffers
- one DRM simple display pipe
- complete-frame updates plus damage-rectangle updates

The DRM update callback converts XRGB8888 to RGB565 when needed, compares the
new pixels with the latest queued image, and narrows oversized compositor
damage to the pixels that actually changed. It copies the newest framebuffer
into a pending buffer and merges its damage into one rectangle. A workqueue sends either that
rectangle or a complete frame, waits for the page-flip acknowledgement, and
then sends the next pending update. USB traffic therefore does not block the
DRM atomic-update callback.

The primary plane exposes `FB_DAMAGE_CLIPS`, which lets a compositor report
the pixels changed by an atomic update. If userspace supplies no damage, the
DRM helper safely returns the complete plane instead.

This driver must be used with firmware that supports protocol command 4,
`RECT_RGB565`. Flash the updated STM32 firmware before loading this version of
the module.

## How Linux discovers the display mode

The driver exposes one fixed mode. Linux asks for it when a program such as
`modetest` examines the connector:

```text
modetest asks DRM for connector modes
                  |
                  v
DRM calls the connector's fill_modes function
                  |
                  v
The DRM helper checks that the connector is connected
                  |
                  v
The helper calls our get_modes function
                  |
                  v
stm32_usb_connector_get_modes()
                  |
                  v
Add the fixed 800x480 mode to the connector
```

No monitor information is read over USB. The 800x480 mode and its timings are
written directly into this driver because the LCD is fixed.

## How a framebuffer reaches the LCD

The Raspberry Pi and STM32 each keep their own frame buffers. A completed Linux
frame travels through them like this:

```text
Application's XRGB8888 or RGB565 DRM framebuffer in Pi memory
                         |
                         v
DRM calls our pipe enable or update function
                         |
                         v
DRM's shadow helper provides a CPU-accessible mapping
                         |
                         v
Convert XRGB8888 to RGB565 when needed
                         |
                         v
CPU copies the latest image into pending_frame
                         |
                         v
Compare pixels, narrow the changed area, and schedule frame_work
                         |
                         v
Worker swaps pending_frame and tx_frame
                         |
                         v
Send one packed rectangle, or a full frame for a large change
                         |
                         v
Pi USB host controller sends the pieces over USB
                         |
                         v
STM32 receives them directly into its back buffer
                         |
                         v
STM32 page-flips at vertical blanking and returns OK
                         |
                         v
STM32 LTDC scans its new front buffer into the LCD
```

`pending_frame` holds the newest frame waiting to be sent. `tx_frame` remains
stable while the worker sends it. If Linux produces more changes during that
transfer, they replace the pending pixels and merge into one bounding
rectangle. Startup and changes covering at least half the display use the
existing full-frame command.

## Where DMA fits

DMA is used below the main framebuffer logic; it is not another framebuffer:

```text
CPU copies pixels into pending_frame and usb_chunk
                         |
                         v
usb_bulk_msg() gives usb_chunk to the Linux USB stack
                         |
                         v
Pi USB host controller may use DMA to move the chunk
between Pi memory and its USB hardware
                         |
                         v
USB cable carries the packet bytes to the STM32
```

The driver's saved `dma_device` has a separate purpose. It identifies the Pi
USB controller as the DMA-capable device to use if DRM imports a framebuffer
shared by another Linux device. Saving that pointer does not start a DMA
transfer and `prefer_shadow = 1` does not mean that there is one back buffer.
It is only a Boolean hint asking DRM helpers to prefer a CPU-mappable shadow
copy.

## Build on the Raspberry Pi

The module must be built against the headers for the Pi's running kernel.
First confirm that this directory exists:

```sh
ls /lib/modules/$(uname -r)/build
```

If it does not exist, install the matching Raspberry Pi kernel headers. Then:

```sh
cd driver
make
```

The source contains compatibility paths for the Linux 6.12 and 6.18 DRM APIs
used by Raspberry Pi OS. Building against the Pi itself is important because
kernel module APIs are not stable between kernel releases.

## Load and verify it

Stop the userspace `usb-display-control` program before loading the driver.
The kernel driver and libusb program cannot claim interface 0 at the same time.

Connect CN8 for board power and CN2 for the USB display connection. Then run:

```sh
sudo insmod stm32_usb_drm.ko
lsusb -d cafe:4010
ls -l /dev/dri
sudo dmesg | tail -n 30
```

Install `modetest` from the distribution's libdrm test tools. Run it from a
text console or stop the desktop compositor first, because `modetest` needs to
control the DRM device. Then inspect the connector and fixed mode:

```sh
sudo modetest -M stm32_usb_drm -c
sudo modetest -M stm32_usb_drm -p
```

Use the connector and CRTC numbers printed by `modetest` to show its test
pattern. `RG16` is libdrm's name for RGB565:

```sh
sudo modetest -M stm32_usb_drm -s CONNECTOR_ID@CRTC_ID:800x480@RG16
```

Press `Enter` to stop `modetest`.

## Unload and hot-unplug tests

```sh
sudo rmmod stm32_usb_drm
```

Also test disconnecting and reconnecting CN2 while the module is loaded. The
driver marks the DRM device unplugged, stops pending work, and allows the USB
core to create a new DRM device when CN2 reconnects.

Useful checks are:

```sh
sudo dmesg -w
sudo modetest -M stm32_usb_drm -c
```

There should be no kernel warning, hang, or use-after-free during repeated
load, display, disconnect, reconnect, and unload cycles.
