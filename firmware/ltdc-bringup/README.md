# STM32 LTDC bring-up

This firmware drives the STM32U5G9J-DK2 LCD with two 800x480 RGB565
framebuffers. A computer can send commands and complete frames over USB:

- fill the screen with one color
- draw a colored rectangle
- replace the complete 800x480 RGB565 frame
- replace one rectangle with packed RGB565 pixels

Each completed change is shown with a tear-free LTDC page flip during vertical
blanking.

The USB-to-display path is:

```text
Computer/libusb <-> USB cable <-> OTG_HS <-> HAL PCD <-> USBX <-> usb_display.c <-> main.c <-> framebuffer/LTDC <-> LCD
```

See the [USB wire overview](../../docs/usb-wire-overview.md) for the descriptor
and packet layouts. See [USBX support files](../../docs/usbx-support-files.md)
for the small configuration and interrupt-adapter files used by USBX.

## Setup

This project uses STM32CubeU5 for the HAL, startup code, LCD components, and
DK2 BSP. A separate BSP clone is not needed.

Clone STM32CubeU5 into the **parent directory of `linux-drm-display`**, so the
two repositories are next to each other. Starting from the
`linux-drm-display` repository root, run:

```sh
cd ..
git clone https://github.com/STMicroelectronics/STM32CubeU5.git
git -C STM32CubeU5 checkout c2846b9581183800cfec48c7e3fb7409aae78cf6
git -C STM32CubeU5 submodule update --init --recursive
```

`git -C STM32CubeU5 ...` means “run this Git command inside the STM32CubeU5
folder.” The checkout selects the tested Cube version, and the final command
downloads its BSP and other component submodules.

The resulting layout is:

```text
workspace/
├── linux-drm-display/
└── STM32CubeU5/
```

## Build and flash

Starting from the `linux-drm-display` repository root:

```sh
cd firmware/ltdc-bringup
make
make flash
```

`make` only builds the firmware. `make flash` builds it if needed and then
programs the board. Connect the board through its CN8 ST-LINK USB-C port before
flashing.

## Try the USB commands

Keep CN8 connected for board power and debugging. Connect a second cable from
the computer to CN2, the user USB-C port. Then build and run the small sender:

```sh
cd ../../host/usb-command
make
./usb-display-control color 0 40 120
./usb-display-control rect 100 80 240 120 255 80 20
./usb-display-control damage 100 80 240 120 20 180 255
./usb-display-control animate 180
```

The first command fills the display. The second draws a rectangle on the
current image. The third sends actual RGB565 pixels for one rectangle. The
fourth repeatedly sends complete 768,000-byte frames. See
`docs/usb-command-protocol.md` for the packet layout.

## If STM32CubeU5 is somewhere else

The Makefile normally looks for `STM32CubeU5` next to `linux-drm-display`. If
you already keep it in another folder, set its location before building:

```sh
cd /path/to/linux-drm-display/firmware/ltdc-bringup
export CUBE_U5_ROOT=/absolute/path/to/STM32CubeU5
make
make flash
```

`make flash` uses `STM32_Programmer_CLI` from `PATH`, or the copy bundled with
STM32CubeIDE on macOS.
