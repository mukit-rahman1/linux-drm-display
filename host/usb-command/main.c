#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libusb.h>

#include "display_protocol.h"

#define USB_TIMEOUT_MS 5000U
#define DEFAULT_ANIMATION_FRAMES 180U
#define ANIMATION_SQUARE_SIZE 96U

_Static_assert(DISPLAY_FRAME_SIZE == 768000U,
               "800x480 RGB565 must use 768000 bytes");

static void write_u16_le(uint8_t *bytes, uint16_t value)
{
  bytes[0] = (uint8_t)value;
  bytes[1] = (uint8_t)(value >> 8U);
}

static void write_u32_le(uint8_t *bytes, uint32_t value)
{
  bytes[0] = (uint8_t)value;
  bytes[1] = (uint8_t)(value >> 8U);
  bytes[2] = (uint8_t)(value >> 16U);
  bytes[3] = (uint8_t)(value >> 24U);
}

static uint32_t read_u32_le(const uint8_t *bytes)
{
  return (uint32_t)bytes[0] |
         ((uint32_t)bytes[1] << 8U) |
         ((uint32_t)bytes[2] << 16U) |
         ((uint32_t)bytes[3] << 24U);
}

static uint16_t rgb565(uint8_t red, uint8_t green, uint8_t blue)
{
  return (uint16_t)((((uint16_t)red & 0xF8U) << 8U) |
                    (((uint16_t)green & 0xFCU) << 3U) |
                    ((uint16_t)blue >> 3U));
}

static int parse_number(const char *text, unsigned long maximum,
                        uint16_t *value)
{
  char *end = NULL;
  unsigned long parsed;

  errno = 0;
  parsed = strtoul(text, &end, 0);
  if ((errno != 0) || (end == text) || (*end != '\0') || (parsed > maximum))
  {
    return -1;
  }

  *value = (uint16_t)parsed;
  return 0;
}

static void print_usage(const char *program)
{
  fprintf(stderr,
          "Usage:\n"
          "  %s color RED GREEN BLUE\n"
          "  %s rect X Y WIDTH HEIGHT RED GREEN BLUE\n"
          "  %s damage X Y WIDTH HEIGHT RED GREEN BLUE\n"
          "  %s animate [FRAME_COUNT]\n",
          program, program, program, program);
}

static const char *status_name(uint8_t status)
{
  switch (status)
  {
    case DISPLAY_STATUS_OK: return "ok";
    case DISPLAY_STATUS_BAD_PACKET: return "bad packet";
    case DISPLAY_STATUS_UNKNOWN_COMMAND: return "unknown command";
    case DISPLAY_STATUS_BAD_RECTANGLE: return "invalid rectangle";
    case DISPLAY_STATUS_BAD_FRAME_LENGTH: return "invalid frame length";
    default: return "unknown status";
  }
}

static int build_command(int argc, char **argv, uint8_t *packet,
                         uint16_t *animation_frames)
{
  uint16_t values[7] = {0};
  uint8_t command;

  *animation_frames = 0U;
  memset(packet, 0, DISPLAY_COMMAND_SIZE);
  write_u32_le(&packet[DISPLAY_COMMAND_MAGIC_OFFSET], DISPLAY_COMMAND_MAGIC);
  packet[DISPLAY_COMMAND_VERSION_OFFSET] = DISPLAY_COMMAND_VERSION;

  if ((argc == 5) && (strcmp(argv[1], "color") == 0))
  {
    for (int index = 0; index < 3; ++index)
    {
      if (parse_number(argv[index + 2], 255U, &values[index]) != 0)
      {
        return -1;
      }
    }

    command = DISPLAY_COMMAND_SET_SCREEN_COLOR;
    packet[DISPLAY_COMMAND_RED_OFFSET] = (uint8_t)values[0];
    packet[DISPLAY_COMMAND_GREEN_OFFSET] = (uint8_t)values[1];
    packet[DISPLAY_COMMAND_BLUE_OFFSET] = (uint8_t)values[2];
  }
  else if ((argc == 9) && (strcmp(argv[1], "rect") == 0))
  {
    for (int index = 0; index < 7; ++index)
    {
      const unsigned long maximum = (index < 4) ? 65535U : 255U;
      if (parse_number(argv[index + 2], maximum, &values[index]) != 0)
      {
        return -1;
      }
    }

    command = DISPLAY_COMMAND_DRAW_RECTANGLE;
    write_u16_le(&packet[DISPLAY_COMMAND_X_OFFSET], values[0]);
    write_u16_le(&packet[DISPLAY_COMMAND_Y_OFFSET], values[1]);
    write_u16_le(&packet[DISPLAY_COMMAND_WIDTH_OFFSET], values[2]);
    write_u16_le(&packet[DISPLAY_COMMAND_HEIGHT_OFFSET], values[3]);
    packet[DISPLAY_COMMAND_RED_OFFSET] = (uint8_t)values[4];
    packet[DISPLAY_COMMAND_GREEN_OFFSET] = (uint8_t)values[5];
    packet[DISPLAY_COMMAND_BLUE_OFFSET] = (uint8_t)values[6];
  }
  else if ((argc == 9) && (strcmp(argv[1], "damage") == 0))
  {
    for (int index = 0; index < 7; ++index)
    {
      const unsigned long maximum = (index < 4) ? 65535U : 255U;
      if (parse_number(argv[index + 2], maximum, &values[index]) != 0)
      {
        return -1;
      }
    }

    if ((values[2] == 0U) || (values[3] == 0U) ||
        (values[0] >= DISPLAY_FRAME_WIDTH) ||
        (values[1] >= DISPLAY_FRAME_HEIGHT) ||
        (values[2] > (DISPLAY_FRAME_WIDTH - values[0])) ||
        (values[3] > (DISPLAY_FRAME_HEIGHT - values[1])))
    {
      return -1;
    }

    command = DISPLAY_COMMAND_RECT_RGB565;
    write_u16_le(&packet[DISPLAY_COMMAND_X_OFFSET], values[0]);
    write_u16_le(&packet[DISPLAY_COMMAND_Y_OFFSET], values[1]);
    write_u16_le(&packet[DISPLAY_COMMAND_WIDTH_OFFSET], values[2]);
    write_u16_le(&packet[DISPLAY_COMMAND_HEIGHT_OFFSET], values[3]);
    packet[DISPLAY_COMMAND_RED_OFFSET] = (uint8_t)values[4];
    packet[DISPLAY_COMMAND_GREEN_OFFSET] = (uint8_t)values[5];
    packet[DISPLAY_COMMAND_BLUE_OFFSET] = (uint8_t)values[6];
  }
  else if (((argc == 2) || (argc == 3)) &&
           (strcmp(argv[1], "animate") == 0))
  {
    *animation_frames = DEFAULT_ANIMATION_FRAMES;
    if ((argc == 3) &&
        ((parse_number(argv[2], 65535U, animation_frames) != 0) ||
         (*animation_frames == 0U)))
    {
      return -1;
    }

    command = DISPLAY_COMMAND_FRAME_RGB565;
    write_u16_le(&packet[DISPLAY_COMMAND_WIDTH_OFFSET], DISPLAY_FRAME_WIDTH);
    write_u16_le(&packet[DISPLAY_COMMAND_HEIGHT_OFFSET], DISPLAY_FRAME_HEIGHT);
  }
  else
  {
    return -1;
  }

  packet[DISPLAY_COMMAND_CODE_OFFSET] = command;
  return 0;
}

static void generate_animation_frame(uint8_t *frame, uint32_t frame_number)
{
  const uint32_t travel = DISPLAY_FRAME_WIDTH - ANIMATION_SQUARE_SIZE;
  const uint32_t cycle = travel * 2U;
  uint32_t square_x = (frame_number * 8U) % cycle;
  const uint16_t background = rgb565(8U, 18U, 36U);
  const uint16_t square = rgb565(255U, 170U, 20U);
  const uint16_t square_center = rgb565(240U, 40U, 40U);

  if (square_x > travel)
  {
    square_x = cycle - square_x;
  }

  for (uint32_t pixel = 0U;
       pixel < (DISPLAY_FRAME_WIDTH * DISPLAY_FRAME_HEIGHT);
       ++pixel)
  {
    write_u16_le(&frame[pixel * DISPLAY_FRAME_BYTES_PER_PIXEL], background);
  }

  for (uint32_t y = 192U; y < (192U + ANIMATION_SQUARE_SIZE); ++y)
  {
    for (uint32_t x = square_x;
         x < (square_x + ANIMATION_SQUARE_SIZE);
         ++x)
    {
      const bool inside_center =
          (x >= (square_x + 16U)) &&
          (x < (square_x + ANIMATION_SQUARE_SIZE - 16U)) &&
          (y >= 208U) &&
          (y < (192U + ANIMATION_SQUARE_SIZE - 16U));
      const uint16_t color = inside_center ? square_center : square;
      const uint32_t pixel = (y * DISPLAY_FRAME_WIDTH) + x;

      write_u16_le(&frame[pixel * DISPLAY_FRAME_BYTES_PER_PIXEL], color);
    }
  }
}

static void generate_damage_payload(uint8_t *payload, uint32_t pixels,
                                    uint16_t color)
{
  for (uint32_t pixel = 0U; pixel < pixels; ++pixel)
  {
    write_u16_le(&payload[pixel * DISPLAY_FRAME_BYTES_PER_PIXEL], color);
  }
}

static int send_request(libusb_device_handle *device,
                        uint8_t *command_packet,
                        uint8_t *payload,
                        int payload_size)
{
  uint8_t response_packet[DISPLAY_RESPONSE_SIZE] = {0};
  int transferred = 0;
  int usb_result;

  usb_result = libusb_bulk_transfer(device,
                                    DISPLAY_USB_ENDPOINT_OUT,
                                    command_packet,
                                    DISPLAY_COMMAND_SIZE,
                                    &transferred,
                                    USB_TIMEOUT_MS);
  if ((usb_result != LIBUSB_SUCCESS) ||
      (transferred != (int)DISPLAY_COMMAND_SIZE))
  {
    fprintf(stderr, "Command transfer failed: %s (%d bytes)\n",
            libusb_error_name(usb_result), transferred);
    return -1;
  }

  if (payload_size > 0)
  {
    transferred = 0;
    usb_result = libusb_bulk_transfer(device,
                                      DISPLAY_USB_ENDPOINT_OUT,
                                      payload,
                                      payload_size,
                                      &transferred,
                                      USB_TIMEOUT_MS);
    if ((usb_result != LIBUSB_SUCCESS) || (transferred != payload_size))
    {
      fprintf(stderr, "Pixel transfer failed: %s (%d of %d bytes)\n",
              libusb_error_name(usb_result), transferred, payload_size);
      return -1;
    }
  }

  transferred = 0;
  usb_result = libusb_bulk_transfer(device,
                                    DISPLAY_USB_ENDPOINT_IN,
                                    response_packet,
                                    DISPLAY_RESPONSE_SIZE,
                                    &transferred,
                                    USB_TIMEOUT_MS);
  if ((usb_result != LIBUSB_SUCCESS) ||
      (transferred != (int)DISPLAY_RESPONSE_SIZE))
  {
    fprintf(stderr, "Response transfer failed: %s (%d bytes)\n",
            libusb_error_name(usb_result), transferred);
    return -1;
  }

  if ((read_u32_le(&response_packet[DISPLAY_RESPONSE_MAGIC_OFFSET]) !=
       DISPLAY_RESPONSE_MAGIC) ||
      (response_packet[DISPLAY_RESPONSE_COMMAND_OFFSET] !=
       command_packet[DISPLAY_COMMAND_CODE_OFFSET]))
  {
    fprintf(stderr, "The STM32 returned a malformed response\n");
    return -1;
  }

  if (response_packet[DISPLAY_RESPONSE_STATUS_OFFSET] != DISPLAY_STATUS_OK)
  {
    fprintf(stderr, "STM32 response: %s\n",
            status_name(response_packet[DISPLAY_RESPONSE_STATUS_OFFSET]));
    return -1;
  }

  return 0;
}

int main(int argc, char **argv)
{
  libusb_context *context = NULL;
  libusb_device_handle *device = NULL;
  uint8_t command_packet[DISPLAY_COMMAND_SIZE];
  uint8_t *frame = NULL;
  uint16_t animation_frames;
  uint8_t command;
  int result = EXIT_FAILURE;
  int usb_result;

  if (build_command(argc, argv, command_packet, &animation_frames) != 0)
  {
    print_usage(argv[0]);
    return EXIT_FAILURE;
  }
  command = command_packet[DISPLAY_COMMAND_CODE_OFFSET];

  usb_result = libusb_init(&context);
  if (usb_result != LIBUSB_SUCCESS)
  {
    fprintf(stderr, "libusb initialization failed: %s\n",
            libusb_error_name(usb_result));
    return EXIT_FAILURE;
  }

  device = libusb_open_device_with_vid_pid(context,
                                            DISPLAY_USB_VENDOR_ID,
                                            DISPLAY_USB_PRODUCT_ID);
  if (device == NULL)
  {
    fprintf(stderr, "USB display %04x:%04x was not found\n",
            DISPLAY_USB_VENDOR_ID, DISPLAY_USB_PRODUCT_ID);
    goto cleanup;
  }

  (void)libusb_set_auto_detach_kernel_driver(device, 1);
  usb_result = libusb_claim_interface(device, DISPLAY_USB_INTERFACE);
  if (usb_result != LIBUSB_SUCCESS)
  {
    fprintf(stderr, "Could not claim interface %u: %s\n",
            DISPLAY_USB_INTERFACE, libusb_error_name(usb_result));
    goto cleanup;
  }

  if (command == DISPLAY_COMMAND_RECT_RGB565)
  {
    const uint32_t width =
        (uint32_t)command_packet[DISPLAY_COMMAND_WIDTH_OFFSET] |
        ((uint32_t)command_packet[DISPLAY_COMMAND_WIDTH_OFFSET + 1U] << 8U);
    const uint32_t height =
        (uint32_t)command_packet[DISPLAY_COMMAND_HEIGHT_OFFSET] |
        ((uint32_t)command_packet[DISPLAY_COMMAND_HEIGHT_OFFSET + 1U] << 8U);
    const uint32_t pixels = width * height;
    const uint32_t payload_size =
        pixels * DISPLAY_FRAME_BYTES_PER_PIXEL;
    const uint16_t color = rgb565(
        command_packet[DISPLAY_COMMAND_RED_OFFSET],
        command_packet[DISPLAY_COMMAND_GREEN_OFFSET],
        command_packet[DISPLAY_COMMAND_BLUE_OFFSET]);

    frame = malloc(payload_size);
    if (frame == NULL)
    {
      fprintf(stderr, "Could not allocate the RGB565 rectangle\n");
      goto release;
    }

    generate_damage_payload(frame, pixels, color);
    if (send_request(device, command_packet, frame, (int)payload_size) == 0)
    {
      printf("Sent a %ux%u RGB565 damage rectangle\n", width, height);
      result = EXIT_SUCCESS;
    }
  }
  else if (animation_frames == 0U)
  {
    if (send_request(device, command_packet, NULL, 0) == 0)
    {
      printf("STM32 response: ok\n");
      result = EXIT_SUCCESS;
    }
  }
  else
  {
    frame = malloc(DISPLAY_FRAME_SIZE);
    if (frame == NULL)
    {
      fprintf(stderr, "Could not allocate the RGB565 frame\n");
      goto release;
    }

    for (uint32_t index = 0U; index < animation_frames; ++index)
    {
      generate_animation_frame(frame, index);
      if (send_request(device, command_packet, frame,
                       (int)DISPLAY_FRAME_SIZE) != 0)
      {
        goto release;
      }
    }

    printf("Sent %u complete RGB565 frames\n", animation_frames);
    result = EXIT_SUCCESS;
  }

release:
  free(frame);
  (void)libusb_release_interface(device, DISPLAY_USB_INTERFACE);
cleanup:
  if (device != NULL)
  {
    libusb_close(device);
  }
  libusb_exit(context);
  return result;
}
