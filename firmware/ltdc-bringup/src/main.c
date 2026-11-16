#include <stddef.h>
#include <stdint.h>

#include "stm32u5xx_hal.h"
#include "stm32u5g9j_discovery_lcd.h"
#include "display_protocol.h"
#include "usb_display.h"

// Test application to send usb cmds (from any laptop) to stm32u5g9j-dk2

/*
Setup
Define a macro that converts 8-bit red, green, and blue values to RGB565
Use the linker script to place two framebuffers at 0x200C0000 and 0x201A0000
Clock config:
    MSI (internal 4MHz) -> main PLL -> 160MHz SYSCLK
    HSE (external 16MHz) -> PLL3 -> 25MHz LTDC pixel clock, set up by LCD BSP

Draw the first frame into the front buffer
Initialize the LCD and LTDC in RGB565 mode
Point LTDC layer 0 at the front buffer
Enable LTDC reload-complete and error interrupts
Initialize the USB-C device port and vendor-specific bulk endpoints

MAIN LOOP:
  Poll the bare-metal USBX state machines
  Receive drawing, full-frame, or rectangle-pixel commands from USB bulk OUT
  Draw the requested change into the back buffer
  Switch framebuffers during vertical blanking
    swapping done in HAL_LTDC_ReloadEventCallback())
  Return a status response through the USB bulk IN endpoint

See docs/memory_layout.txt for the program's SRAM layout
See docs/page-flip-sequence.txt for the page-flip flow
 */

#define DISPLAY_WIDTH       800U
#define DISPLAY_HEIGHT      480U
#define FRAMEBUFFER_PIXELS  (DISPLAY_WIDTH * DISPLAY_HEIGHT)
#define FRAMEBUFFER_BYTES   (FRAMEBUFFER_PIXELS * sizeof(uint16_t))
#define SQUARE_SIZE         72U
#define LTDC_IRQ_PRIORITY   5U

// Convert 24-bit RGB to RGB565
#define RGB565(r, g, b)     ((uint16_t)((((uint16_t)(r) & 0xF8U) << 8U) | \
              (((uint16_t)(g) & 0xFCU) << 3U) | ((uint16_t)(b) >> 3U)))

/* The linker puts each array in a different SRAM region. D-cache remains off,
   so CPU writes are immediately visible to LTDC. The 32-byte alignment will
   also be useful when cache maintenance or DMA is added later. */
__attribute__((section(".framebuffer_front"), aligned(32), used))
static uint16_t framebuffer_front[FRAMEBUFFER_PIXELS];

__attribute__((section(".framebuffer_back"), aligned(32), used))
static uint16_t framebuffer_back[FRAMEBUFFER_PIXELS];

_Static_assert(FRAMEBUFFER_BYTES == 768000U,
               "800x480 RGB565 must use 768000 bytes");
_Static_assert(DISPLAY_WIDTH == DISPLAY_FRAME_WIDTH,
               "Firmware and USB protocol widths must match");
_Static_assert(DISPLAY_HEIGHT == DISPLAY_FRAME_HEIGHT,
               "Firmware and USB protocol heights must match");
_Static_assert(FRAMEBUFFER_BYTES == DISPLAY_FRAME_SIZE,
               "Framebuffer and USB frame sizes must match");
_Static_assert(sizeof(framebuffer_front) == FRAMEBUFFER_BYTES,
               "Front RGB565 framebuffer must be 768000 bytes");
_Static_assert(sizeof(framebuffer_back) == FRAMEBUFFER_BYTES,
               "Back RGB565 framebuffer must be 768000 bytes");

/* The interrupt changes these pointers after LTDC completes a page flip. */
static uint16_t *volatile front_buffer = framebuffer_front;
static uint16_t *volatile back_buffer = framebuffer_back;
static volatile uint32_t page_flip_pending;
static volatile uint32_t ltdc_error_code;

static void system_clock_config(void);
static void render_animation_frame(uint16_t *target, uint32_t square_x);
static void queue_page_flip(void);
static void wait_for_page_flip(void);
static uint8_t apply_usb_command(const usb_display_command_t *command);
static void fill_rect(uint16_t *target, uint32_t x, uint32_t y,
                      uint32_t width, uint32_t height, uint16_t color);
static void copy_rect(uint16_t *target, const uint16_t *source,
                      uint32_t x, uint32_t y,
                      uint32_t width, uint32_t height);
static void put_pixel(uint16_t *target, uint32_t x, uint32_t y,
                      uint16_t color);
static void draw_text(uint16_t *target, uint32_t x, uint32_t y,
                      const char *text, uint32_t scale, uint16_t foreground);
static const uint8_t *glyph_for(char character);
static void error_handler(void);

int main(void)
{
  usb_display_command_t active_command = {0};

  /*
  HAL Init sets up common STM32 HAL features and the 1ms SysTick.

  Clock Config:
    MSI = Multi-Speed Internal oscillator. It runs at 4MHz here.
    HSE = High-Speed External oscillator. The board provides 16MHz.
    PLL = Phase-Locked Loop. It multiplies/divides a clock source.

    MSI -> main PLL -> 160MHz SYSCLK for the CPU and system buses.
    HSE -> PLL3 -> 25MHz LTDC pixel clock. The LCD BSP sets this up later.
    APB1/2/3 use the 160MHz system clock with no extra division.
  */
  HAL_Init();
  system_clock_config();

  /* Instruction cache is safe here. Data cache intentionally remains off. */
  if (HAL_ICACHE_Enable() != HAL_OK)
  {
    error_handler();
  }

  /* Confirm that the linker placed both large arrays where we expected. */
  if (((uintptr_t)framebuffer_front != (uintptr_t)LCD_FRONT_BUFFER_ADDRESS) ||
      ((uintptr_t)framebuffer_back != (uintptr_t)LCD_BACK_BUFFER_ADDRESS))
  {
    error_handler();
  }

  /* LTDC will display this complete first frame as soon as it starts. */
  render_animation_frame(framebuffer_front, 0U);
  copy_rect(framebuffer_back, framebuffer_front, 0U, 0U,
            DISPLAY_WIDTH, DISPLAY_HEIGHT);

  if (BSP_LCD_InitEx(0U, LCD_ORIENTATION_LANDSCAPE,
                     LCD_PIXEL_FORMAT_RGB565,
                     DISPLAY_WIDTH, DISPLAY_HEIGHT) != BSP_ERROR_NONE)
  {
    error_handler();
  }

  /* The first visible page is the front framebuffer. */
  if (BSP_LCD_SetLayerAddress(0U, 0U,
                             (uint32_t)(uintptr_t)framebuffer_front) !=
                             BSP_ERROR_NONE)
  {
    error_handler();
  }

  if (BSP_LCD_SetBrightness(0U, 80U) != BSP_ERROR_NONE)
  {
    error_handler();
  }

  /* Reload-complete (normal) and error events can now reach our interrupt handlers.
     Needed mainly for when LTDC finished vblank reload, NVIC interrupts the CPU.
     Set prio, clear pending IRQ, and enable IRQ */
  HAL_NVIC_SetPriority(LTDC_IRQn, LTDC_IRQ_PRIORITY, 0U);
  HAL_NVIC_ClearPendingIRQ(LTDC_IRQn);
  HAL_NVIC_EnableIRQ(LTDC_IRQn);

  HAL_NVIC_SetPriority(LTDC_ER_IRQn, LTDC_IRQ_PRIORITY, 0U);
  HAL_NVIC_ClearPendingIRQ(LTDC_ER_IRQn);
  HAL_NVIC_EnableIRQ(LTDC_ER_IRQn);

  if (!usb_display_init())
  {
    error_handler();
  }

  while (1)
  {
    /* Run USBX so it can receive new USB data. */
    usb_display_task();

    /* Discard any partial USB update by restoring the hidden buffer. */
    if (usb_display_transfer_aborted())
    {
      copy_rect(back_buffer, front_buffer, 0U, 0U,
                DISPLAY_WIDTH, DISPLAY_HEIGHT);
    }

    /* Take one complete command when it is ready. */
    if (usb_display_command_take(&active_command))
    {
      if (active_command.command == DISPLAY_COMMAND_FRAME_RGB565)
      {
        if (!usb_display_frame_start(back_buffer, FRAMEBUFFER_BYTES))
        {
          usb_display_command_complete(DISPLAY_STATUS_BAD_FRAME_LENGTH);
        }
      }
      else if (active_command.command == DISPLAY_COMMAND_RECT_RGB565)
      {
        if (!usb_display_rectangle_start(back_buffer,
                                         DISPLAY_WIDTH * sizeof(uint16_t)))
        {
          usb_display_command_complete(DISPLAY_STATUS_BAD_FRAME_LENGTH);
        }
      }
      else
      {
        usb_display_command_complete(apply_usb_command(&active_command));
      }
    }

    if (usb_display_frame_ready())
    {
      queue_page_flip();
      wait_for_page_flip();

      if (active_command.command == DISPLAY_COMMAND_RECT_RGB565)
      {
        copy_rect(back_buffer, front_buffer,
                  active_command.x, active_command.y,
                  active_command.width, active_command.height);
      }
      else
      {
        copy_rect(back_buffer, front_buffer, 0U, 0U,
                  DISPLAY_WIDTH, DISPLAY_HEIGHT);
      }
      usb_display_command_complete(DISPLAY_STATUS_OK);
    }

    if (ltdc_error_code != 0U)
    {
      error_handler();
    }

    /* USB, LTDC, or the 1 ms SysTick interrupt will wake the CPU again. */
    __WFI();
  }
}

/**
 * @brief Draw one complete animation frame into a framebuffer.
 * @param target Framebuffer where the pixels will be written.
 * @param square_x X position of the moving square's left edge.
 */
static void render_animation_frame(uint16_t *target, uint32_t square_x)
{
  const uint16_t background = RGB565(8U, 16U, 32U);
  const uint16_t grid = RGB565(24U, 42U, 66U);

  /* Paint every pixel so the back buffer contains one complete frame.
     The framebuffer is a flat 1D array. */
  for (uint32_t pixel = 0U; pixel < FRAMEBUFFER_PIXELS; ++pixel)
  {
    target[pixel] = background;
  }

  /* Stationary grid lines provide a reference behind the moving square. */
  for (uint32_t x = 0U; x < DISPLAY_WIDTH; x += 100U)
  {
    fill_rect(target, x, 0U, 2U, DISPLAY_HEIGHT, grid);
  }
  for (uint32_t y = 0U; y < DISPLAY_HEIGHT; y += 80U)
  {
    fill_rect(target, 0U, y, DISPLAY_WIDTH, 2U, grid);
  }

  fill_rect(target, 0U, 203U, DISPLAY_WIDTH, 82U, RGB565(12U, 26U, 48U));
  fill_rect(target, square_x, 208U, SQUARE_SIZE, SQUARE_SIZE,
            LCD_COLOR_RGB565_YELLOW);
  fill_rect(target, square_x + 8U, 216U, SQUARE_SIZE - 16U,
            SQUARE_SIZE - 16U, LCD_COLOR_RGB565_RED);

  /* Text is drawn by our own tiny bitmap routine, not an ST graphics helper. */
  fill_rect(target, 18U, 18U, 316U, 42U, LCD_COLOR_RGB565_BLACK);
  draw_text(target, 30U, 25U, "STM32 RGB565", 4U,
            LCD_COLOR_RGB565_WHITE);

  /* A bright border confirms that the complete frame is visible. */
  fill_rect(target, 0U, 0U, DISPLAY_WIDTH, 2U, LCD_COLOR_RGB565_MAGENTA);
  fill_rect(target, 0U, DISPLAY_HEIGHT - 2U, DISPLAY_WIDTH, 2U,
            LCD_COLOR_RGB565_MAGENTA);
  fill_rect(target, 0U, 0U, 2U, DISPLAY_HEIGHT, LCD_COLOR_RGB565_MAGENTA);
  fill_rect(target, DISPLAY_WIDTH - 2U, 0U, 2U, DISPLAY_HEIGHT,
            LCD_COLOR_RGB565_MAGENTA);
}

static void queue_page_flip(void)
{
  /* Order the framebuffer writes before telling LTDC about the completed page. */
  __DMB();

  /* Stage the back-buffer address. It is not active yet. */
  if (HAL_LTDC_SetAddress_NoReload(&hlcd_ltdc,
                                  (uint32_t)(uintptr_t)back_buffer,
                                  0U) != HAL_OK)
  {
    error_handler();
  }

  page_flip_pending = 1U;

  /* Apply the shadow address at the next vertical blanking interval. */
  if (HAL_LTDC_Reload(&hlcd_ltdc, LTDC_RELOAD_VERTICAL_BLANKING) != HAL_OK)
  {
    error_handler();
  }
}

static void wait_for_page_flip(void)
{
  /* Keep USB enumeration alive while LTDC waits for vertical blanking. */
  while (page_flip_pending != 0U)
  {
    usb_display_task();
    if (ltdc_error_code != 0U)
    {
      error_handler();
    }
    __WFI();
  }
}

/**
 * @brief Apply one USB display command and page-flip the completed frame.
 * @param command Parsed command received from the bulk OUT endpoint.
 * @return Protocol status returned to the Linux sender.
 */
static uint8_t apply_usb_command(const usb_display_command_t *command)
{
  const uint16_t color = RGB565(command->red, command->green, command->blue);

  // Fill background cmd
  if (command->command == DISPLAY_COMMAND_SET_SCREEN_COLOR)
  {
    fill_rect(back_buffer, 0U, 0U, DISPLAY_WIDTH, DISPLAY_HEIGHT, color);
  }

  // Draw rectangle cmd
  else if (command->command == DISPLAY_COMMAND_DRAW_RECTANGLE)
  {
    if ((command->width == 0U) || (command->height == 0U) ||
        (command->x >= DISPLAY_WIDTH) || (command->y >= DISPLAY_HEIGHT) ||
        (command->width > (DISPLAY_WIDTH - command->x)) ||
        (command->height > (DISPLAY_HEIGHT - command->y)))
    {
      return DISPLAY_STATUS_BAD_RECTANGLE;
    }

    fill_rect(back_buffer, command->x, command->y,
              command->width, command->height, color);
  }
  else
  {
    return DISPLAY_STATUS_UNKNOWN_COMMAND;
  }

  queue_page_flip();
  wait_for_page_flip();

  if (command->command == DISPLAY_COMMAND_DRAW_RECTANGLE)
  {
    copy_rect(back_buffer, front_buffer, command->x, command->y,
              command->width, command->height);
  }
  else
  {
    copy_rect(back_buffer, front_buffer, 0U, 0U,
              DISPLAY_WIDTH, DISPLAY_HEIGHT);
  }
  return DISPLAY_STATUS_OK;
}

/**
 * @brief Fill a rectangle with one color.
 * @param target Framebuffer where the pixels will be written.
 * @param x X position of the rectangle's left edge.
 * @param y Y position of the rectangle's top edge.
 * @param width Rectangle width in pixels.
 * @param height Rectangle height in pixels.
 * @param color RGB565 color used to fill the rectangle.
 */
static void fill_rect(uint16_t *target, uint32_t x, uint32_t y,
                      uint32_t width, uint32_t height, uint16_t color)
{
  for (uint32_t row = y; row < (y + height); ++row)
  {
    for (uint32_t column = x; column < (x + width); ++column)
    {
      put_pixel(target, column, row, color);
    }
  }
}

/* Keep the same changed pixels in both buffers after a page flip. */
static void copy_rect(uint16_t *target, const uint16_t *source,
                      uint32_t x, uint32_t y,
                      uint32_t width, uint32_t height)
{
  for (uint32_t row = y; row < (y + height); ++row)
  {
    for (uint32_t column = x; column < (x + width); ++column)
    {
      target[(row * DISPLAY_WIDTH) + column] =
          source[(row * DISPLAY_WIDTH) + column];
    }
  }
}

static void put_pixel(uint16_t *target, uint32_t x, uint32_t y,
                      uint16_t color)
{
  if ((x < DISPLAY_WIDTH) && (y < DISPLAY_HEIGHT))
  {
    target[(y * DISPLAY_WIDTH) + x] = color;
  }
}

static void draw_text(uint16_t *target, uint32_t x, uint32_t y,
                      const char *text, uint32_t scale, uint16_t foreground)
{
  while (*text != '\0')
  {
    const uint8_t *glyph = glyph_for(*text++);

    for (uint32_t column = 0U; column < 5U; ++column)
    {
      for (uint32_t row = 0U; row < 7U; ++row)
      {
        if ((glyph[column] & (1U << row)) != 0U)
        {
          fill_rect(target, x + (column * scale), y + (row * scale),
                    scale, scale, foreground);
        }
      }
    }

    x += 6U * scale;
  }
}

// Tiny bitmap mapping
static const uint8_t *glyph_for(char character)
{
  static const uint8_t blank[5] = {0x00U, 0x00U, 0x00U, 0x00U, 0x00U};
  static const uint8_t two[5]   = {0x42U, 0x61U, 0x51U, 0x49U, 0x46U};
  static const uint8_t three[5] = {0x21U, 0x41U, 0x45U, 0x4BU, 0x31U};
  static const uint8_t five[5]  = {0x27U, 0x45U, 0x45U, 0x45U, 0x39U};
  static const uint8_t six[5]   = {0x3CU, 0x4AU, 0x49U, 0x49U, 0x30U};
  static const uint8_t b[5]     = {0x7FU, 0x49U, 0x49U, 0x49U, 0x36U};
  static const uint8_t g[5]     = {0x3EU, 0x41U, 0x49U, 0x49U, 0x7AU};
  static const uint8_t m[5]     = {0x7FU, 0x02U, 0x0CU, 0x02U, 0x7FU};
  static const uint8_t r[5]     = {0x7FU, 0x09U, 0x19U, 0x29U, 0x46U};
  static const uint8_t s[5]     = {0x46U, 0x49U, 0x49U, 0x49U, 0x31U};
  static const uint8_t t[5]     = {0x01U, 0x01U, 0x7FU, 0x01U, 0x01U};

  switch (character)
  {
    case '2': return two;
    case '3': return three;
    case '5': return five;
    case '6': return six;
    case 'B': return b;
    case 'G': return g;
    case 'M': return m;
    case 'R': return r;
    case 'S': return s;
    case 'T': return t;
    default:  return blank;
  }
}

/* HAL calls this after the vblank reload takes effect.
   NOTE: HAL uses __weak keyword for their placeholder version. Allows a new definition */
void HAL_LTDC_ReloadEventCallback(LTDC_HandleTypeDef *handle)
{
  if ((handle == &hlcd_ltdc) && (page_flip_pending != 0U))
  {
    uint16_t *old_front = front_buffer;
    front_buffer = back_buffer;
    back_buffer = old_front;
    page_flip_pending = 0U;
  }
}

/* Record the error in the interrupt; the main loop enters error_handler. */
void HAL_LTDC_ErrorCallback(LTDC_HandleTypeDef *handle)
{
  if (handle == &hlcd_ltdc)
  {
    ltdc_error_code = handle->ErrorCode;
  }
}

static void system_clock_config(void)
{
  RCC_ClkInitTypeDef clock = {0};
  RCC_OscInitTypeDef oscillator = {0};

  __HAL_RCC_PWR_CLK_ENABLE();
  if (HAL_PWREx_ControlVoltageScaling(PWR_REGULATOR_VOLTAGE_SCALE1) != HAL_OK)
  {
    error_handler();
  }
  if (HAL_PWREx_ConfigSupply(PWR_SMPS_SUPPLY) != HAL_OK)
  {
    error_handler();
  }
  __HAL_RCC_PWR_CLK_DISABLE();

  oscillator.OscillatorType = RCC_OSCILLATORTYPE_MSI | RCC_OSCILLATORTYPE_HSE;
  oscillator.MSIState = RCC_MSI_ON;
  oscillator.HSEState = RCC_HSE_ON;
  oscillator.MSIClockRange = RCC_MSIRANGE_4;
  oscillator.MSICalibrationValue = RCC_MSICALIBRATION_DEFAULT;
  /* SYSCLK = ((MSI 4 MHz / PLLM(1)) * PLLN(80)) / PLLR(2) = 160 MHz. */
  oscillator.PLL.PLLState = RCC_PLL_ON;
  oscillator.PLL.PLLSource = RCC_PLLSOURCE_MSI;
  oscillator.PLL.PLLMBOOST = RCC_PLLMBOOST_DIV1;
  oscillator.PLL.PLLM = 1U;
  oscillator.PLL.PLLN = 80U;
  oscillator.PLL.PLLR = 2U;
  oscillator.PLL.PLLP = 2U;
  oscillator.PLL.PLLQ = 2U;
  oscillator.PLL.PLLFRACN = 0U;
  oscillator.PLL.PLLRGE = RCC_PLLVCIRANGE_0;
  if (HAL_RCC_OscConfig(&oscillator) != HAL_OK)
  {
    error_handler();
  }

  clock.ClockType = RCC_CLOCKTYPE_SYSCLK | RCC_CLOCKTYPE_HCLK |
                    RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2 |
                    RCC_CLOCKTYPE_PCLK3;
  clock.SYSCLKSource = RCC_SYSCLKSOURCE_PLLCLK;
  clock.AHBCLKDivider = RCC_SYSCLK_DIV1;
  clock.APB1CLKDivider = RCC_HCLK_DIV1;
  clock.APB2CLKDivider = RCC_HCLK_DIV1;
  clock.APB3CLKDivider = RCC_HCLK_DIV1;
  // Flash cannot supply instructions as fast as 160 MHz. Allow four wait states.
  if (HAL_RCC_ClockConfig(&clock, FLASH_LATENCY_4) != HAL_OK)
  {
    error_handler();
  }
}

static void error_handler(void)
{
  __disable_irq();
  while (1)
  {
  }
}
