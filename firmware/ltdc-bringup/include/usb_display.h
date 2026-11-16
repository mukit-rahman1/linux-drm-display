#ifndef USB_DISPLAY_H
#define USB_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

typedef struct
{
  uint8_t command;
  uint8_t red;
  uint8_t green;
  uint8_t blue;
  uint16_t x;
  uint16_t y;
  uint16_t width;
  uint16_t height;
} usb_display_command_t;

/* Initialize the board's USB-C device port and the vendor bulk interface. */
bool usb_display_init(void);

/* Advance USB enumeration and bulk-transfer state machines. */
void usb_display_task(void);

/* Return one received command to main(), if one is ready. */
bool usb_display_command_take(usb_display_command_t *command);

/* Receive RGB565 chunks into the supplied back framebuffer. */
bool usb_display_frame_start(void *buffer, uint32_t length);

/* Receive a packed RGB565 rectangle into the supplied back framebuffer. */
bool usb_display_rectangle_start(void *buffer, uint32_t stride_bytes);

/* Report that all bytes for the current RGB565 update have arrived. */
bool usb_display_frame_ready(void);

/* Report and clear a partial pixel transfer that must be discarded. */
bool usb_display_transfer_aborted(void);

/* Queue the response sent after main() finishes handling the command. */
void usb_display_command_complete(uint8_t status);

/* Called by the real OTG_HS interrupt handler. */
void usb_display_irq_handler(void);

#endif
