# USBX support files

These small files adapt the USBX library to our bare-metal STM32 project.

```text
ux_user.h          = settings used while building USBX
ux_stm32_config.h  = settings connecting USBX to STM32 hardware
ux_interrupt.c     = short interrupt-lock helpers required by USBX
stm32u5xx_it.c     = the actual USB, LTDC, and SysTick interrupt handlers
```

## `ux_user.h`

`ux_user.h` is mainly a compile-time settings file. The Makefile defines
`UX_INCLUDE_USER_DEFINE_FILE`, which tells USBX to include this header while
USBX itself is being compiled.

It does not need a matching `ux_user.c` file because these settings select and
size USBX code before the program runs.

| Setting | Meaning |
|---|---|
| `UX_STANDALONE` | Do not use ThreadX or another RTOS. We repeatedly call `ux_system_tasks_run()` instead. |
| `UX_DEVICE_SIDE_ONLY` | Build the USB-device functionality. We are not using the STM32 as a USB host. |
| `UX_MAX_SLAVE_CLASS_DRIVER = 1` | Allow one USB class driver: our data-pump class. |
| `UX_MAX_SLAVE_INTERFACES = 1` | Allow one interface: interface 0. |
| `UX_SLAVE_REQUEST_CONTROL_MAX_LENGTH = 256` | Use up to 256 bytes for control requests such as descriptor transfers. |
| `UX_SLAVE_REQUEST_DATA_MAX_LENGTH = 16384` | Let each USBX data-pump working transfer contain up to 16 KiB. At high speed, that groups 32 physical 512-byte USB packets. |
| `UX_PERIODIC_RATE = 1000` | USBX timing uses 1,000 timing units per second. |

The `tx_interrupt_control()` function is `static inline`, so its complete body
is also in the header. USBX's generic port expects this ThreadX-shaped hook,
even though our project runs without ThreadX.

## `ux_stm32_config.h`

This file configures USBX's STM32 Device Controller Driver, or DCD.

```c
#ifndef UX_STM32_CONFIG_H
#define UX_STM32_CONFIG_H
```

These lines are an include guard. They stop the compiler from processing the
same header twice. They do not check whether the HAL file exists.

```c
#include "stm32u5xx_hal.h"
```

This provides STM32 HAL types such as `PCD_HandleTypeDef`.

```c
#define UX_DCD_STM32_MAX_ED 9U
```

The name means:

```text
DCD = Device Controller Driver
ED  = USBX internal Endpoint Descriptor / endpoint state record
9   = endpoint numbers 0 through 8
```

This does not create nine active endpoints. It gives the STM32 USBX driver
space to track the endpoint numbers supported by the OTG_HS hardware.

An internal ED remembers which endpoint it represents, its direction, whether
it is active, whether a transfer is running, and whether it is stalled. It is
not the seven-byte endpoint descriptor sent to the computer during
enumeration.

## `ux_interrupt.c`

Despite its filename, this is not the USB interrupt handler. It gives USBX a
way to protect a short piece of shared internal work:

```text
Read the old PRIMASK value
          |
          v
Temporarily block normal interrupts
          |
          v
USBX safely changes shared state
          |
          v
Restore the old PRIMASK value
```

`PRIMASK` is a Cortex-M CPU register:

```text
PRIMASK = 0  normal maskable interrupts are enabled
PRIMASK = 1  normal maskable interrupts are blocked
```

Restoring the saved value is important:

```text
Previously enabled: save 0 -> disable -> restore 0
Previously disabled: save 1 -> disable -> restore 1
```

Calling `__enable_irq()` unconditionally could incorrectly enable interrupts
that another part of the program intentionally left disabled.

The interruption is only delayed for a short critical section. The USB
controller is not turned off, and a pending hardware interrupt can run after
PRIMASK is restored.

## The real USB interrupt

Yes, this project uses the OTG_HS hardware interrupt. It is separate from the
LTDC page-flip interrupt.

```text
USB hardware event
  -> OTG_HS_IRQHandler()
  -> usb_display_irq_handler()
  -> HAL_PCD_IRQHandler()
  -> HAL and USBX process the low-level USB event
```

```text
LTDC reaches vertical blanking
  -> LTDC_IRQHandler()
  -> HAL_LTDC_IRQHandler()
  -> HAL_LTDC_ReloadEventCallback()
  -> swap the front and back framebuffer pointers
```

The two interrupt paths are independent. Briefly blocking interrupts inside a
USBX critical section may delay both paths for a few instructions, but it does
not connect USB processing to the page flip.

## When OTG_HS interrupts happen

An OTG_HS interrupt does not mean "one complete frame arrived." It reports
lower-level USB hardware events.

It can happen when:

- The computer resets or configures the USB device during enumeration.
- A control request or descriptor request arrives.
- An OUT packet arrives from the computer.
- An IN packet or transfer finishes going to the computer.
- The USB link is suspended, resumed, or reports an error.

For a complete RGB565 frame:

```text
Host starts one 768,000-byte libusb transfer
                  |
                  v
USB divides it into many packets of at most 512 bytes
                  |
                  v
        One packet arrives
                  |
                  v
OTG_HS hardware puts it in the receive FIFO
                  |
                  v
OTG_HS raises an interrupt
                  |
                  v
HAL_PCD_IRQHandler() sees RXFLVL
                  |
                  v
HAL reads the packet into USBX's endpoint buffer
                  |
                  v
HAL advances its receive pointer and byte count
                  |
                  v
OEPINT / XFRC reports that the current receive chunk completed
                  |
                  v
HAL and the USBX controller driver mark the chunk complete
                  |
                  v
Interrupt returns
                  |
                  v
usb_display_task() runs the USBX data-pump state machine
                  |
                  v
USBX copies the chunk into the next position in back_buffer
                  |
                  +--------------------+
                  | More frame bytes?  |
                  +---------+----------+
                            |
                    yes ----+---- no
                     |             |
                     +--> receive  |
                          another  |
                          packet   |
                                   v
usb_display_task() sees all 768,000 bytes complete
                  |
                  v
usb_display_frame_ready() becomes true
                  |
                  v
main() requests one LTDC page flip
```

Important events inside `HAL_PCD_IRQHandler()`:

```text
RXFLVL
    Receive FIFO level interrupt.
    Packet data is waiting in the USB receive FIFO.
    HAL reads it into USBX's endpoint buffer.

OEPINT / XFRC
    OUT endpoint interrupt / transfer-complete flag.
    The current receive chunk completed.
    USBX can process it and request the next chunk.

TXFE
    Transmit FIFO empty flag for an IN endpoint.
    HAL puts more outgoing bytes into the USB transmit FIFO.
    We use this path while sending the ACK1 response.

IEPINT / XFRC
    IN endpoint interrupt / transfer-complete flag.
    The outgoing transfer completed at the device side.
    HAL and USBX can finish the ACK1 send operation.
```

The exact number of USB interrupts per frame is a controller-driver detail.
Our application should not depend on that number.

The Start-of-Frame interrupt is disabled in our PCD configuration, so the CPU
does not receive a USB interrupt merely for every regular USB time marker.

The firmware therefore uses both mechanisms:

```text
OTG_HS interrupt     = handle immediate low-level USB hardware events
usb_display_task()   = advance the higher-level USBX transfer state machines
```

After a USB interrupt wakes `__WFI()`, the main loop runs again and calls
`usb_display_task()`.

## Current bidirectional-endpoint setting

Our interface uses endpoint number 1 in both directions:

```text
0x01 = endpoint 1 OUT
0x81 = endpoint 1 IN
```

`UX_DCD_STM32_MAX_ED = 9` only sets the number of endpoint slots. It does not
enable separate IN and OUT records for the same endpoint number.

`ux_user.h` also defines:

```c
#define UX_DEVICE_BIDIRECTIONAL_ENDPOINT_SUPPORT
```

ST's USB-device examples for this board enable that option. It allows the
STM32 USBX driver to track endpoint `0x01` and endpoint `0x81` separately.
