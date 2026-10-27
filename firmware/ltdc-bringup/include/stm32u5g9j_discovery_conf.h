#ifndef STM32U5G9J_DISCOVERY_CONF_H
#define STM32U5G9J_DISCOVERY_CONF_H

#include "stm32u5xx_hal.h"

/* The linker script reserves exactly 750 KiB here for one RGB565 frame. */
#define LCD_LAYER_0_ADDRESS 0x200C0000U

/* Unused in the single-buffer milestone, but required by the BSP interface. */
#define LCD_LAYER_1_ADDRESS 0x20200000U

#define USE_COM_LOG         0U
#define USE_BSP_COM_FEATURE 0U

#endif /* STM32U5G9J_DISCOVERY_CONF_H */
