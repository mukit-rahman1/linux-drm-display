#ifndef STM32U5G9J_DISCOVERY_CONF_H
#define STM32U5G9J_DISCOVERY_CONF_H

#include "stm32u5xx_hal.h"

/* LTDC layer 0 alternates between these two RGB565 framebuffer pages. */
#define LCD_FRONT_BUFFER_ADDRESS 0x200C0000U
#define LCD_BACK_BUFFER_ADDRESS  0x201A0000U

/* The ST LCD BSP expects this name for layer 0's initial address. */
#define LCD_LAYER_0_ADDRESS LCD_FRONT_BUFFER_ADDRESS

// NOTE: The back framebuffer is also used by LTDC layer 0.

#define USE_COM_LOG         0U
#define USE_BSP_COM_FEATURE 0U

#endif /* STM32U5G9J_DISCOVERY_CONF_H */
