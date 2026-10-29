# STM32 LTDC bring-up

This firmware animates a square on the STM32U5G9J-DK2 LCD using two 800x480
RGB565 framebuffers and tear-free LTDC page flips during vertical blanking.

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
