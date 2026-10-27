#include <stddef.h>
#include <stdint.h>

#include "stm32u5xx_hal.h"
#include "stm32u5g9j_discovery_lcd.h"

/*
Setup
Define a macro that converts 8-bit red, green, and blue values to RGB565
Use the linker script to place the framebuffer at 0x200C0000
Clock config:
    MSI (internal 4MHz) -> main PLL -> 160MHz SYSCLK
    HSE (external 16MHz) -> PLL3 -> 25MHz LTDC pixel clock, set up by LCD BSP

Draw pixels into SRAM
Confirm framebuffer address
Initialize the LCD and LTDC in RGB565 mode
Set the LTDC layer 0 framebuffer address
Idle with WFI while LTDC keeps scanning the framebuffer

See docs/memory_layout.txt for the program's SRAM layout
 */

#define DISPLAY_WIDTH       800U
#define DISPLAY_HEIGHT      480U
#define FRAMEBUFFER_PIXELS  (DISPLAY_WIDTH * DISPLAY_HEIGHT)

// Convert 24-bit RGB to RGB565
#define RGB565(r, g, b)     ((uint16_t)((((uint16_t)(r) & 0xF8U) << 8U) | \
              (((uint16_t)(g) & 0xFCU) << 3U) | ((uint16_t)(b) >> 3U)))

/* The linker script places this array at LCD_LAYER_0_ADDRESS (0x200C0000). D-cache remains
   disabled during bring-up, so. CPU writes are immediately visible to LTDC.

   Makes its addres start cleanly on a 32B boundary to help with caches & DMA */
__attribute__((section(".framebuffer"), aligned(32), used))
static uint16_t framebuffer[FRAMEBUFFER_PIXELS];

_Static_assert(sizeof(framebuffer) == 768000U,
               "RGB565 framebuffer size must be 768000 bytes");

static void system_clock_config(void);
static void draw_test_pattern(void);
static void fill_rect(uint32_t x, uint32_t y, uint32_t width,
                      uint32_t height, uint16_t color);
static void put_pixel(uint32_t x, uint32_t y, uint16_t color);
static void draw_text(uint32_t x, uint32_t y, const char *text,
                      uint32_t scale, uint16_t foreground);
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

  // Draw framebuffer pixels into SRAM. Before init LCD and LTDC
  draw_test_pattern();

  if ((uintptr_t)framebuffer != (uintptr_t)LCD_LAYER_0_ADDRESS)
  {
    error_handler();
  }

  if (BSP_LCD_InitEx(0U, LCD_ORIENTATION_LANDSCAPE,
                     LCD_PIXEL_FORMAT_RGB565,
                     DISPLAY_WIDTH, DISPLAY_HEIGHT) != BSP_ERROR_NONE)
  {
    error_handler();
  }

  // Notify the LTDC about the framebuffer address for LCD instance 0 and Layer 0
  if (BSP_LCD_SetLayerAddress(0U, 0U, (uint32_t)(uintptr_t)framebuffer) !=
      BSP_ERROR_NONE)
  {
    error_handler();
  }

  if (BSP_LCD_SetBrightness(0U, 80U) != BSP_ERROR_NONE)
  {
    error_handler();
  }

  while (1)
  {
    /* Sleep until an interrupt. SysTick wakes the CPU every 1ms, then this
       loop puts it back to sleep. LTDC keeps reading the screen by itself. */
    __WFI();
  }
}

static void draw_test_pattern(void)
{
  static const uint16_t bars[5] = {
    LCD_COLOR_RGB565_RED,
    LCD_COLOR_RGB565_GREEN,
    LCD_COLOR_RGB565_BLUE,
    LCD_COLOR_RGB565_WHITE,
    LCD_COLOR_RGB565_BLACK,
  };

  /* Five 160-pixel bars cover the upper 360 rows. */
  for (uint32_t bar = 0U; bar < 5U; ++bar)
  {
    fill_rect(bar * 160U, 0U, 160U, 360U, bars[bar]);
  }

  /* The bottom region encodes X in red/blue and Y in green. */
  for (uint32_t y = 360U; y < DISPLAY_HEIGHT; ++y)
  {
    const uint8_t green = (uint8_t)(((y - 360U) * 255U) / 119U);

    for (uint32_t x = 0U; x < DISPLAY_WIDTH; ++x)
    {
      const uint8_t red = (uint8_t)((x * 255U) / (DISPLAY_WIDTH - 1U));
      const uint8_t blue = (uint8_t)(255U - red);
      put_pixel(x, y, RGB565(red, green, blue));
    }
  }

  /* A diagonal makes swapped axes or incorrect stride immediately obvious. */
  for (uint32_t y = 0U; y < DISPLAY_HEIGHT; ++y)
  {
    const uint32_t x = (y * (DISPLAY_WIDTH - 1U)) / (DISPLAY_HEIGHT - 1U);
    put_pixel(x, y, LCD_COLOR_RGB565_YELLOW);
    if ((x + 1U) < DISPLAY_WIDTH)
    {
      put_pixel(x + 1U, y, LCD_COLOR_RGB565_YELLOW);
    }
  }

  /* A one-pixel magenta border verifies every physical edge. */
  for (uint32_t x = 0U; x < DISPLAY_WIDTH; ++x)
  {
    put_pixel(x, 0U, LCD_COLOR_RGB565_MAGENTA);
    put_pixel(x, DISPLAY_HEIGHT - 1U, LCD_COLOR_RGB565_MAGENTA);
  }
  for (uint32_t y = 0U; y < DISPLAY_HEIGHT; ++y)
  {
    put_pixel(0U, y, LCD_COLOR_RGB565_MAGENTA);
    put_pixel(DISPLAY_WIDTH - 1U, y, LCD_COLOR_RGB565_MAGENTA);
  }

  /* Text is drawn by our own tiny bitmap routine, not an ST graphics helper. */
  fill_rect(18U, 18U, 316U, 42U, LCD_COLOR_RGB565_BLACK);
  draw_text(30U, 25U, "STM32 RGB565", 4U, LCD_COLOR_RGB565_WHITE);
}

static void fill_rect(uint32_t x, uint32_t y, uint32_t width,
                      uint32_t height, uint16_t color)
{
  for (uint32_t row = y; row < (y + height); ++row)
  {
    for (uint32_t column = x; column < (x + width); ++column)
    {
      put_pixel(column, row, color);
    }
  }
}

static void put_pixel(uint32_t x, uint32_t y, uint16_t color)
{
  if ((x < DISPLAY_WIDTH) && (y < DISPLAY_HEIGHT))
  {
    framebuffer[(y * DISPLAY_WIDTH) + x] = color;
  }
}

static void draw_text(uint32_t x, uint32_t y, const char *text,
                      uint32_t scale, uint16_t foreground)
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
          fill_rect(x + (column * scale), y + (row * scale),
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
  // Flash memory can not supply instructions as fast as 160Mhz. Allow four wait states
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
