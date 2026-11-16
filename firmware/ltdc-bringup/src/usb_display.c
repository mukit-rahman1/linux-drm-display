#include "usb_display.h"

#include <stddef.h>

#include "display_protocol.h"
#include "stm32u5xx_hal.h"
#include "ux_api.h"
#include "ux_device_class_dpump.h"
#include "ux_dcd_stm32.h"
#include "ux_device_stack.h"
#include "ux_system.h"

/* Includes two 16 KiB bulk-endpoint buffers and USBX's internal objects. */
#define USB_MEMORY_SIZE       (96U * 1024U)
#define USB_DETECT_PIN        GPIO_PIN_1
#define USB_DETECT_PORT       GPIOA
#define USB_IRQ_PRIORITY      6U
#define USB_VENDOR_CLASS      0xFFU
#define USB_RX_FIFO_WORDS     0x200U
#define USB_EP0_TX_FIFO_WORDS 0x10U
#define USB_EP1_TX_FIFO_WORDS 0x80U

/*
STM32U5GJ9's built-in USB controller is capable of operating as either USB host and USB device
  Device mode is used here.
*/

/*
Purpose of this file:
  Make the STM32 appear as our USB display device to the computer.
  Receive command packets and RGB565 frame bytes from the USB bulk OUT endpoint.
  Check and unpack the command packets so main.c can act on them.
  Send an OK or error response through the USB bulk IN endpoint.

  main.c still performs the drawing
  and LTDC page flips.

USBX is the USB software stack included with STM32Cube. It handles USB
enumeration, descriptors, interfaces, endpoints, and transfers.

PCD means Peripheral Controller Driver. It is the STM32 HAL layer that controls
the OTG_HS USB hardware underneath USBX.

main.c <-> USBX <-> HAL PCD <-> OTG_HS hardware <-> USB cable
*/


typedef enum
{
  USB_TRANSFER_RECEIVE,
  USB_TRANSFER_COMMAND_READY,
  USB_TRANSFER_WAIT_FOR_APPLICATION,
  USB_TRANSFER_RECEIVE_FRAME,
  USB_TRANSFER_RECEIVE_RECTANGLE,
  USB_TRANSFER_FRAME_READY,
  USB_TRANSFER_SEND_RESPONSE,
} usb_transfer_state_t;

PCD_HandleTypeDef hpcd_USB_OTG_HS;

static ULONG usb_memory[USB_MEMORY_SIZE / sizeof(ULONG)];
static UX_SLAVE_CLASS_DPUMP *dpump_instance;
static usb_display_command_t received_command;
static usb_transfer_state_t transfer_state;
static bool usb_controller_started;
static bool usb_msp_failed;
static bool pixel_transfer_aborted;
static uint8_t command_packet[DISPLAY_COMMAND_SIZE];
static uint8_t response_packet[DISPLAY_RESPONSE_SIZE];
static uint8_t *frame_buffer;
static ULONG frame_length;
static uint8_t rectangle_chunk[DISPLAY_TRANSFER_CHUNK_SIZE];
static uint32_t rectangle_payload_length;
static uint32_t rectangle_payload_offset;
static uint32_t rectangle_stride_bytes;

/* USB 2.0 high-speed device: one vendor interface and two bulk endpoints. */
static UCHAR device_framework_high_speed[] = {
  /* Device descriptor. */
  0x12U, 0x01U, 0x00U, 0x02U, 0x00U, 0x00U, 0x00U, 0x40U,
  (UCHAR)(DISPLAY_USB_VENDOR_ID & 0xFFU),
  (UCHAR)(DISPLAY_USB_VENDOR_ID >> 8U),
  (UCHAR)(DISPLAY_USB_PRODUCT_ID & 0xFFU),
  (UCHAR)(DISPLAY_USB_PRODUCT_ID >> 8U),
  0x00U, 0x01U, 0x01U, 0x02U, 0x03U, 0x01U,

  /* Device qualifier descriptor. */
  0x0AU, 0x06U, 0x00U, 0x02U, 0x00U, 0x00U, 0x00U, 0x40U,
  0x01U, 0x00U,

  /* Configuration descriptor: 32 total bytes, one interface. */
  0x09U, 0x02U, 0x20U, 0x00U, 0x01U, 0x01U, 0x00U, 0x80U,
  0x32U,

  /* Vendor-specific interface descriptor. */
  0x09U, 0x04U, DISPLAY_USB_INTERFACE, 0x00U, 0x02U,
  USB_VENDOR_CLASS, 0x00U, 0x00U, 0x00U,

  /* Bulk OUT endpoint, 512-byte maximum packet. */
  0x07U, 0x05U, DISPLAY_USB_ENDPOINT_OUT, 0x02U, 0x00U, 0x02U, 0x00U,

  /* Bulk IN endpoint, 512-byte maximum packet. */
  0x07U, 0x05U, DISPLAY_USB_ENDPOINT_IN, 0x02U, 0x00U, 0x02U, 0x00U,
};

/* Full-speed fallback uses the same interface with 64-byte bulk packets. */
static UCHAR device_framework_full_speed[] = {
  /* Device descriptor. */
  0x12U, 0x01U, 0x00U, 0x02U, 0x00U, 0x00U, 0x00U, 0x40U,
  (UCHAR)(DISPLAY_USB_VENDOR_ID & 0xFFU),
  (UCHAR)(DISPLAY_USB_VENDOR_ID >> 8U),
  (UCHAR)(DISPLAY_USB_PRODUCT_ID & 0xFFU),
  (UCHAR)(DISPLAY_USB_PRODUCT_ID >> 8U),
  0x00U, 0x01U, 0x01U, 0x02U, 0x03U, 0x01U,

  /* Configuration descriptor: 32 total bytes, one interface. */
  0x09U, 0x02U, 0x20U, 0x00U, 0x01U, 0x01U, 0x00U, 0x80U,
  0x32U,

  /* Vendor-specific interface descriptor. */
  0x09U, 0x04U, DISPLAY_USB_INTERFACE, 0x00U, 0x02U,
  USB_VENDOR_CLASS, 0x00U, 0x00U, 0x00U,

  /* Bulk OUT endpoint, 64-byte maximum packet. */
  0x07U, 0x05U, DISPLAY_USB_ENDPOINT_OUT, 0x02U, 0x40U, 0x00U, 0x00U,

  /* Bulk IN endpoint, 64-byte maximum packet. */
  0x07U, 0x05U, DISPLAY_USB_ENDPOINT_IN, 0x02U, 0x40U, 0x00U, 0x00U,
};

/* USBX string format: language, string index, byte length, ASCII bytes. */
static UCHAR string_framework[] = {
  0x09U, 0x04U, 0x01U, 12U,
  'O', 'p', 'e', 'n', ' ', 'D', 'i', 's', 'p', 'l', 'a', 'y',

  0x09U, 0x04U, 0x02U, 17U,
  'S', 'T', 'M', '3', '2', ' ', 'U', 'S', 'B', ' ',
  'D', 'i', 's', 'p', 'l', 'a', 'y',

  0x09U, 0x04U, 0x03U, 4U,
  '0', '0', '0', '1',
};

static UCHAR language_id_framework[] = {0x09U, 0x04U};
static UCHAR display_class_name[] = "display_bulk";

static uint16_t read_u16_le(const uint8_t *bytes)
{
  return (uint16_t)((uint16_t)bytes[0] |
                    ((uint16_t)bytes[1] << 8U));
}

static uint32_t read_u32_le(const uint8_t *bytes)
{
  return (uint32_t)bytes[0] |
         ((uint32_t)bytes[1] << 8U) |
         ((uint32_t)bytes[2] << 16U) |
         ((uint32_t)bytes[3] << 24U);
}

static void write_u32_le(uint8_t *bytes, uint32_t value)
{
  bytes[0] = (uint8_t)value;
  bytes[1] = (uint8_t)(value >> 8U);
  bytes[2] = (uint8_t)(value >> 16U);
  bytes[3] = (uint8_t)(value >> 24U);
}

static void reset_transfer_state(void)
{
  frame_buffer = NULL;
  frame_length = 0U;
  rectangle_payload_length = 0U;
  rectangle_payload_offset = 0U;
  rectangle_stride_bytes = 0U;
  transfer_state = USB_TRANSFER_RECEIVE;
}

static void abort_transfer_state(void)
{
  if ((transfer_state == USB_TRANSFER_RECEIVE_FRAME) ||
      (transfer_state == USB_TRANSFER_RECEIVE_RECTANGLE))
  {
    pixel_transfer_aborted = true;
  }
  reset_transfer_state();
}

static void prepare_response(uint8_t command, uint8_t status)
{
  if (((transfer_state == USB_TRANSFER_RECEIVE_FRAME) ||
       (transfer_state == USB_TRANSFER_RECEIVE_RECTANGLE)) &&
      (status != DISPLAY_STATUS_OK))
  {
    pixel_transfer_aborted = true;
  }

  for (uint32_t index = 0U; index < DISPLAY_RESPONSE_SIZE; ++index)
  {
    response_packet[index] = 0U;
  }

  write_u32_le(&response_packet[DISPLAY_RESPONSE_MAGIC_OFFSET],
               DISPLAY_RESPONSE_MAGIC);
  response_packet[DISPLAY_RESPONSE_COMMAND_OFFSET] = command;
  response_packet[DISPLAY_RESPONSE_STATUS_OFFSET] = status;
  frame_buffer = NULL;
  frame_length = 0U;
  rectangle_payload_length = 0U;
  rectangle_payload_offset = 0U;
  rectangle_stride_bytes = 0U;
  transfer_state = USB_TRANSFER_SEND_RESPONSE;
}

static void parse_command(void)
{
  received_command.command = command_packet[DISPLAY_COMMAND_CODE_OFFSET];
  received_command.red = command_packet[DISPLAY_COMMAND_RED_OFFSET];
  received_command.green = command_packet[DISPLAY_COMMAND_GREEN_OFFSET];
  received_command.blue = command_packet[DISPLAY_COMMAND_BLUE_OFFSET];
  received_command.x = read_u16_le(&command_packet[DISPLAY_COMMAND_X_OFFSET]);
  received_command.y = read_u16_le(&command_packet[DISPLAY_COMMAND_Y_OFFSET]);
  received_command.width =
      read_u16_le(&command_packet[DISPLAY_COMMAND_WIDTH_OFFSET]);
  received_command.height =
      read_u16_le(&command_packet[DISPLAY_COMMAND_HEIGHT_OFFSET]);
}

static bool rectangle_is_valid(const usb_display_command_t *command)
{
  return (command->width != 0U) &&
         (command->height != 0U) &&
         (command->x < DISPLAY_FRAME_WIDTH) &&
         (command->y < DISPLAY_FRAME_HEIGHT) &&
         (command->width <= (DISPLAY_FRAME_WIDTH - command->x)) &&
         (command->height <= (DISPLAY_FRAME_HEIGHT - command->y));
}

/* Copy one packed USB chunk into its rows in the full framebuffer. */
static bool copy_rectangle_chunk(uint32_t length)
{
  const uint32_t packed_row_bytes =
      (uint32_t)received_command.width * DISPLAY_FRAME_BYTES_PER_PIXEL;
  uint32_t source_offset = 0U;

  while (source_offset < length)
  {
    const uint32_t packed_offset =
        rectangle_payload_offset + source_offset;
    const uint32_t row = packed_offset / packed_row_bytes;
    const uint32_t column_byte = packed_offset % packed_row_bytes;
    uint32_t copy_length = packed_row_bytes - column_byte;
    uint32_t destination_offset;

    if (row >= received_command.height)
    {
      return false;
    }
    if (copy_length > (length - source_offset))
    {
      copy_length = length - source_offset;
    }

    destination_offset =
        ((uint32_t)received_command.y + row) * rectangle_stride_bytes +
        ((uint32_t)received_command.x * DISPLAY_FRAME_BYTES_PER_PIXEL) +
        column_byte;

    for (uint32_t index = 0U; index < copy_length; ++index)
    {
      frame_buffer[destination_offset + index] =
          rectangle_chunk[source_offset + index];
    }
    source_offset += copy_length;
  }

  rectangle_payload_offset += length;
  return true;
}

static void dpump_activate(void *instance)
{
  dpump_instance = (UX_SLAVE_CLASS_DPUMP *)instance;
  reset_transfer_state();
}

static void dpump_deactivate(void *instance)
{
  (void)instance;
  dpump_instance = UX_NULL;
  abort_transfer_state();
}

/* USBX's data-pump class normally uses class code 0x99. This entry keeps its
   bulk-transfer implementation but matches our standard vendor class 0xFF. */
static UINT display_class_entry(UX_SLAVE_CLASS_COMMAND *command)
{
  switch (command->ux_slave_class_command_request)
  {
    case UX_SLAVE_CLASS_COMMAND_INITIALIZE:
      return _ux_device_class_dpump_initialize(command);
    case UX_SLAVE_CLASS_COMMAND_QUERY:
      return (command->ux_slave_class_command_class == USB_VENDOR_CLASS) ?
             UX_SUCCESS : UX_NO_CLASS_MATCH;
    case UX_SLAVE_CLASS_COMMAND_ACTIVATE:
      return _ux_device_class_dpump_activate(command);
    case UX_SLAVE_CLASS_COMMAND_CHANGE:
      return _ux_device_class_dpump_change(command);
    case UX_SLAVE_CLASS_COMMAND_DEACTIVATE:
      return _ux_device_class_dpump_deactivate(command);
    case UX_SLAVE_CLASS_COMMAND_REQUEST:
      return UX_SUCCESS;
    default:
      return UX_FUNCTION_NOT_SUPPORTED;
  }
}

static bool usb_vbus_present(void)
{
  return HAL_GPIO_ReadPin(USB_DETECT_PORT, USB_DETECT_PIN) == GPIO_PIN_SET;
}

static bool usb_pcd_init(void)
{
  hpcd_USB_OTG_HS.Instance = USB_OTG_HS;
  hpcd_USB_OTG_HS.Init.dev_endpoints = 9U;
  hpcd_USB_OTG_HS.Init.speed = PCD_SPEED_HIGH;
  hpcd_USB_OTG_HS.Init.phy_itface = USB_OTG_HS_EMBEDDED_PHY;
  hpcd_USB_OTG_HS.Init.Sof_enable = DISABLE;
  hpcd_USB_OTG_HS.Init.low_power_enable = DISABLE;
  hpcd_USB_OTG_HS.Init.lpm_enable = DISABLE;
  hpcd_USB_OTG_HS.Init.use_dedicated_ep1 = DISABLE;
  hpcd_USB_OTG_HS.Init.vbus_sensing_enable = DISABLE;
  hpcd_USB_OTG_HS.Init.dma_enable = DISABLE;

  if ((HAL_PCD_Init(&hpcd_USB_OTG_HS) != HAL_OK) || usb_msp_failed)
  {
    return false;
  }

  if ((HAL_PCDEx_SetRxFiFo(&hpcd_USB_OTG_HS, USB_RX_FIFO_WORDS) != HAL_OK) ||
      (HAL_PCDEx_SetTxFiFo(&hpcd_USB_OTG_HS, 0U,
                          USB_EP0_TX_FIFO_WORDS) != HAL_OK) ||
      (HAL_PCDEx_SetTxFiFo(&hpcd_USB_OTG_HS, 1U,
                          USB_EP1_TX_FIFO_WORDS) != HAL_OK))
  {
    return false;
  }

  return true;
}

static void update_usb_connection(void)
{
  const bool vbus_present = usb_vbus_present();

  if (vbus_present && !usb_controller_started)
  {
    if (HAL_PCD_Start(&hpcd_USB_OTG_HS) == HAL_OK)
    {
      usb_controller_started = true;
    }
  }
  else if (!vbus_present && usb_controller_started)
  {
    ux_device_stack_disconnect();
    (void)HAL_PCD_Stop(&hpcd_USB_OTG_HS);
    usb_controller_started = false;
    dpump_instance = UX_NULL;
    abort_transfer_state();
  }
}

bool usb_display_init(void)
{
  GPIO_InitTypeDef gpio = {0};
  UX_SLAVE_CLASS_DPUMP_PARAMETER parameter = {0};

  __HAL_RCC_GPIOA_CLK_ENABLE();
  gpio.Pin = USB_DETECT_PIN;
  gpio.Mode = GPIO_MODE_INPUT;
  gpio.Pull = GPIO_NOPULL;
  HAL_GPIO_Init(USB_DETECT_PORT, &gpio);

  __HAL_RCC_PWR_CLK_ENABLE();
  HAL_PWREx_DisableUCPDDeadBattery();
  __HAL_RCC_PWR_CLK_DISABLE();

  if (!usb_pcd_init())
  {
    return false;
  }

  /*
  USBX uses this memory for its own internal objects:
    USB device information
    Endpoint structures
    Endpoint transfer buffers
    Descriptor information
    Data-pump class state
    Enumeration state
    Temporary control-transfer data
*/
  if (ux_system_initialize(usb_memory, sizeof(usb_memory), UX_NULL, 0U) !=
      UX_SUCCESS)
  {
    return false;
  }

  if (ux_device_stack_initialize(device_framework_high_speed,
                                 sizeof(device_framework_high_speed),
                                 device_framework_full_speed,
                                 sizeof(device_framework_full_speed),
                                 string_framework,
                                 sizeof(string_framework),
                                 language_id_framework,
                                 sizeof(language_id_framework),
                                 UX_NULL) != UX_SUCCESS)
  {
    return false;
  }

  parameter.ux_slave_class_dpump_instance_activate = dpump_activate;
  parameter.ux_slave_class_dpump_instance_deactivate = dpump_deactivate;

  if (ux_device_stack_class_register(display_class_name,
                                     display_class_entry,
                                     1U,
                                     DISPLAY_USB_INTERFACE,
                                     &parameter) != UX_SUCCESS)
  {
    return false;
  }

  if (ux_dcd_stm32_initialize((ULONG)USB_OTG_HS,
                              (ULONG)&hpcd_USB_OTG_HS) != UX_SUCCESS)
  {
    return false;
  }

  reset_transfer_state();
  update_usb_connection();
  return true;
}

void usb_display_task(void)
{
  ULONG actual_length = 0U;
  UINT state;

  update_usb_connection();
  if (!usb_controller_started)
  {
    return;
  }

  (void)ux_system_tasks_run();
  if (dpump_instance == UX_NULL)
  {
    return;
  }

  if (transfer_state == USB_TRANSFER_RECEIVE)
  {
    state = ux_device_class_dpump_read_run(dpump_instance,
                                           command_packet,
                                           DISPLAY_COMMAND_SIZE,
                                           &actual_length);
    if (state == UX_STATE_NEXT)
    {
      const uint32_t magic =
          read_u32_le(&command_packet[DISPLAY_COMMAND_MAGIC_OFFSET]);
      const uint8_t version =
          command_packet[DISPLAY_COMMAND_VERSION_OFFSET];

      if ((actual_length != DISPLAY_COMMAND_SIZE) ||
          (magic != DISPLAY_COMMAND_MAGIC) ||
          (version != DISPLAY_COMMAND_VERSION))
      {
        prepare_response(command_packet[DISPLAY_COMMAND_CODE_OFFSET],
                         DISPLAY_STATUS_BAD_PACKET);
      }
      else
      {
        parse_command();
        if ((received_command.command == DISPLAY_COMMAND_FRAME_RGB565) &&
            ((received_command.width != DISPLAY_FRAME_WIDTH) ||
             (received_command.height != DISPLAY_FRAME_HEIGHT)))
        {
          prepare_response(received_command.command,
                           DISPLAY_STATUS_BAD_FRAME_LENGTH);
        }
        else if ((received_command.command == DISPLAY_COMMAND_RECT_RGB565) &&
                 !rectangle_is_valid(&received_command))
        {
          prepare_response(received_command.command,
                           DISPLAY_STATUS_BAD_RECTANGLE);
        }
        else
        {
          transfer_state = USB_TRANSFER_COMMAND_READY;
        }
      }
    }
    else if (state == UX_STATE_EXIT)
    {
      reset_transfer_state();
    }
  }
  else if (transfer_state == USB_TRANSFER_RECEIVE_FRAME)
  {
    for (uint32_t step = 0U; step < 2U; ++step)
    {
      state = ux_device_class_dpump_read_run(dpump_instance,
                                             frame_buffer,
                                             frame_length,
                                             &actual_length);
      if (state == UX_STATE_NEXT)
      {
        if (actual_length == frame_length)
        {
          transfer_state = USB_TRANSFER_FRAME_READY;
        }
        else
        {
          prepare_response(DISPLAY_COMMAND_FRAME_RGB565,
                           DISPLAY_STATUS_BAD_FRAME_LENGTH);
        }
        break;
      }
      else if (state == UX_STATE_EXIT)
      {
        abort_transfer_state();
        break;
      }
    }
  }
  /* Receive the rectangle's pixel data one chunk at a time. */
  else if (transfer_state == USB_TRANSFER_RECEIVE_RECTANGLE)
  {
    const uint32_t remaining =
        rectangle_payload_length - rectangle_payload_offset;

    /* The final chunk may be smaller than the normal chunk size. */
    const ULONG request_length =
        (remaining > DISPLAY_TRANSFER_CHUNK_SIZE) ?
        DISPLAY_TRANSFER_CHUNK_SIZE : (ULONG)remaining;

    state = ux_device_class_dpump_read_run(dpump_instance,
                                           rectangle_chunk,
                                           request_length,
                                           &actual_length);
    if (state == UX_STATE_NEXT)
    {
      if ((actual_length != request_length) ||
          !copy_rectangle_chunk((uint32_t)actual_length))
      {
        prepare_response(DISPLAY_COMMAND_RECT_RGB565,
                         DISPLAY_STATUS_BAD_FRAME_LENGTH);
      }
      else if (rectangle_payload_offset == rectangle_payload_length)
      {
        transfer_state = USB_TRANSFER_FRAME_READY;
      }
    }
    else if (state == UX_STATE_EXIT)
    {
      abort_transfer_state();
    }
  }
  else if (transfer_state == USB_TRANSFER_SEND_RESPONSE)
  {
    state = ux_device_class_dpump_write_run(dpump_instance,
                                            response_packet,
                                            DISPLAY_RESPONSE_SIZE,
                                            &actual_length);
    if ((state == UX_STATE_NEXT) || (state == UX_STATE_EXIT))
    {
      reset_transfer_state();
    }
  }
}

bool usb_display_command_take(usb_display_command_t *command)
{
  if ((command == NULL) ||
      (transfer_state != USB_TRANSFER_COMMAND_READY))
  {
    return false;
  }

  *command = received_command;
  transfer_state = USB_TRANSFER_WAIT_FOR_APPLICATION;
  return true;
}

bool usb_display_frame_start(void *buffer, uint32_t length)
{
  if ((buffer == NULL) ||
      (length != DISPLAY_FRAME_SIZE) ||
      (received_command.command != DISPLAY_COMMAND_FRAME_RGB565) ||
      (transfer_state != USB_TRANSFER_WAIT_FOR_APPLICATION))
  {
    return false;
  }

  frame_buffer = (uint8_t *)buffer;
  frame_length = (ULONG)length;
  transfer_state = USB_TRANSFER_RECEIVE_FRAME;
  return true;
}

bool usb_display_rectangle_start(void *buffer, uint32_t stride_bytes)
{
  if ((buffer == NULL) ||
      (stride_bytes !=
       (DISPLAY_FRAME_WIDTH * DISPLAY_FRAME_BYTES_PER_PIXEL)) ||
      (received_command.command != DISPLAY_COMMAND_RECT_RGB565) ||
      !rectangle_is_valid(&received_command) ||
      (transfer_state != USB_TRANSFER_WAIT_FOR_APPLICATION))
  {
    return false;
  }

  frame_buffer = (uint8_t *)buffer;
  rectangle_stride_bytes = stride_bytes;
  rectangle_payload_length =
      (uint32_t)received_command.width * received_command.height *
      DISPLAY_FRAME_BYTES_PER_PIXEL;
  rectangle_payload_offset = 0U;
  transfer_state = USB_TRANSFER_RECEIVE_RECTANGLE;
  return true;
}

bool usb_display_frame_ready(void)
{
  return transfer_state == USB_TRANSFER_FRAME_READY;
}

bool usb_display_transfer_aborted(void)
{
  const bool aborted = pixel_transfer_aborted;

  pixel_transfer_aborted = false;
  return aborted;
}

void usb_display_command_complete(uint8_t status)
{
  if ((transfer_state == USB_TRANSFER_WAIT_FOR_APPLICATION) ||
      (transfer_state == USB_TRANSFER_FRAME_READY))
  {
    prepare_response(received_command.command, status);
  }
}

void usb_display_irq_handler(void)
{
  HAL_PCD_IRQHandler(&hpcd_USB_OTG_HS);
}

void HAL_PCD_MspInit(PCD_HandleTypeDef *handle)
{
  RCC_PeriphCLKInitTypeDef peripheral_clock = {0};

  if (handle->Instance != USB_OTG_HS)
  {
    return;
  }

  __HAL_RCC_SYSCFG_CLK_ENABLE();

  peripheral_clock.PeriphClockSelection = RCC_PERIPHCLK_USBPHY;
  peripheral_clock.UsbPhyClockSelection = RCC_USBPHYCLKSOURCE_HSE;
  if (HAL_RCCEx_PeriphCLKConfig(&peripheral_clock) != HAL_OK)
  {
    usb_msp_failed = true;
    return;
  }

  HAL_SYSCFG_SetOTGPHYReferenceClockSelection(SYSCFG_OTG_HS_PHY_CLK_SELECT_1);
  __HAL_RCC_USB_OTG_HS_CLK_ENABLE();
  __HAL_RCC_USBPHYC_CLK_ENABLE();

  __HAL_RCC_PWR_CLK_ENABLE();
  HAL_PWREx_EnableVddUSB();
  HAL_PWREx_EnableUSBHSTranceiverSupply();
  __HAL_RCC_PWR_CLK_DISABLE();

  HAL_SYSCFG_EnableOTGPHY(SYSCFG_OTG_HS_PHY_ENABLE);

  HAL_NVIC_SetPriority(OTG_HS_IRQn, USB_IRQ_PRIORITY, 0U);
  HAL_NVIC_ClearPendingIRQ(OTG_HS_IRQn);
  HAL_NVIC_EnableIRQ(OTG_HS_IRQn);
}

void HAL_PCD_MspDeInit(PCD_HandleTypeDef *handle)
{
  if (handle->Instance == USB_OTG_HS)
  {
    HAL_NVIC_DisableIRQ(OTG_HS_IRQn);
    __HAL_RCC_USB_OTG_HS_CLK_DISABLE();
    __HAL_RCC_USBPHYC_CLK_DISABLE();
  }
}
