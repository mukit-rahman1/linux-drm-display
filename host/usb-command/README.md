# USB command sender

This small `libusb` program sends commands and complete RGB565 frames to the
STM32 firmware.

Build it on the Pi or another Linux computer:

```sh
sudo apt install build-essential pkg-config libusb-1.0-0-dev
make
```

Connect the host to the board's user USB-C port, CN2. Then try:

```sh
./usb-display-control color 0 40 120
./usb-display-control rect 100 80 240 120 255 80 20
./usb-display-control damage 100 80 240 120 20 180 255
./usb-display-control animate 180
```

`rect` sends the small command that asks the STM32 to draw one solid
rectangle. `damage` sends actual packed RGB565 pixels for one rectangle. It is
useful for testing the same partial-update command used by the DRM driver.

The animation is generated on the computer. Each animation frame is a complete
800x480 RGB565 framebuffer containing exactly 768,000 bytes.

If Linux reports a permissions error, run the command once with `sudo`. A udev
rule can be added later when the development VID/PID has been replaced with
IDs assigned to the project.
