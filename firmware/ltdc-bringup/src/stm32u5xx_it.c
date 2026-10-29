#include "stm32u5xx_hal.h"
#include "stm32u5g9j_discovery_lcd.h"

void NMI_Handler(void)
{
}

void HardFault_Handler(void)
{
  while (1)
  {
  }
}

void MemManage_Handler(void)
{
  while (1)
  {
  }
}

void BusFault_Handler(void)
{
  while (1)
  {
  }
}

void UsageFault_Handler(void)
{
  while (1)
  {
  }
}

void SVC_Handler(void)
{
}

void DebugMon_Handler(void)
{
}

void PendSV_Handler(void)
{
}

void SysTick_Handler(void)
{
  HAL_IncTick();
}

/* LTDC uses this interrupt when a vertical-blank reload has completed. */
void LTDC_IRQHandler(void)
{
  HAL_LTDC_IRQHandler(&hlcd_ltdc);
}

/* Transfer errors and FIFO underruns arrive on LTDC's error interrupt. */
void LTDC_ER_IRQHandler(void)
{
  HAL_LTDC_IRQHandler(&hlcd_ltdc);
}
