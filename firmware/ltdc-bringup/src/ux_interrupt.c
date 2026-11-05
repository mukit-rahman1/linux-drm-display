#include "stm32u5xx.h"
#include "ux_api.h"

/* Save the old interrupt state, then briefly block interrupts for USBX. */
ALIGN_TYPE _ux_utility_interrupt_disable(VOID)
{
  ALIGN_TYPE old_state = (ALIGN_TYPE)__get_PRIMASK();

  __disable_irq();
  return old_state;
}

/* Restore the same interrupt state USBX found before its protected work. */
VOID _ux_utility_interrupt_restore(ALIGN_TYPE old_state)
{
  // PRIMASK is a small Cortex-M CPU register controlling normal maskable interrupts
  __set_PRIMASK((uint32_t)old_state);
}
