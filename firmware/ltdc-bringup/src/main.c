#include <stddef.h>
#include <stdint.h>

#include "stm32u5xx_hal.h"
#include "stm32u5g9j_discovery_lcd.h"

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

MAIN LOOP:
  Move the square left or right by changing only its X coordinate
  Draw the next frame into the back buffer
  Ask LTDC to switch framebuffer addresses during vertical blanking
    swapping done in HAL_LTDC_ReloadEventCallback())
  Do not draw another frame till LTDC stopped scaning the old front buffer
  Repeat to animate a moving square without tearing

See docs/memory_layout.txt for the program's SRAM layout
See docs/page-flip-call-stack.txt for the page-flip flow
 */

#define DISPLAY_WIDTH       800U
#define DISPLAY_HEIGHT      480U
#define FRAMEBUFFER_PIXELS  (DISPLAY_WIDTH * DISPLAY_HEIGHT)
#define FRAMEBUFFER_BYTES   (FRAMEBUFFER_PIXELS * sizeof(uint16_t))
#define SQUARE_SIZE         72U
#define SQUARE_STEP         6U
#define SQUARE_MAX_X        (DISPLAY_WIDTH - SQUARE_SIZE)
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
static void fill_rect(uint16_t *target, uint32_t x, uint32_t y,
                      uint32_t width, uint32_t height, uint16_t color);
static void put_pixel(uint16_t *target, uint32_t x, uint32_t y,
                      uint16_t color);
static void draw_text(uint16_t *target, uint32_t x, uint32_t y,
                      const char *text, uint32_t scale, uint16_t foreground);
static const uint8_t *glyph_for(char character);
static void error_handler(void);

int main(void)
{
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
  uint32_t square_x = 0U;
  uint32_t moving_right = 1U;
  render_animation_frame(framebuffer_front, square_x);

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

  // Simple moving animation
  while (1)
  {
    if (moving_right != 0U)
    {
      if (square_x >= (SQUARE_MAX_X - SQUARE_STEP))
      {
        square_x = SQUARE_MAX_X;
        moving_right = 0U;
      }
      else
      {
        square_x += SQUARE_STEP;
      }
    }
    else if (square_x <= SQUARE_STEP)
    {
      square_x = 0U;
      moving_right = 1U;
    }
    else
    {
      square_x -= SQUARE_STEP;
    }

    /* Only draw into the back buffer. LTDC is still scanning front_buffer.
       Double buffering takes place here to avoid screen tearing.
       NOTE: front_buffer and back_buffer swap roles in the reload callback. */
    render_animation_frame(back_buffer, square_x);
    queue_page_flip();

    /* The reload callback clears this after the address changes at vblank.
       SysTick may also wake WFI, so always check the flag again.
       This prevents the CPU from drawing another frame until the callback
       confirms that LTDC stopped scanning the old front buffer. */
    while (page_flip_pending != 0U)
    {
      if (ltdc_error_code != 0U)
      {
        error_handler();
      }
      __WFI();
    }

    /* Also catch an error if the page flip completed before this loop ran. */
    if (ltdc_error_code != 0U)
    {
      error_handler();
    }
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
  /* Finish all SRAM writes before telling LTDC about the completed page. */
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
