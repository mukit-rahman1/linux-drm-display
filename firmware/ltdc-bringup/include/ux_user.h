#ifndef UX_USER_H
#define UX_USER_H

/* Run USBX by repeatedly calling ux_system_tasks_run(), without ThreadX. */
#define UX_STANDALONE
#define UX_DEVICE_SIDE_ONLY

/* Endpoint 1 is used in both OUT (0x01) and IN (0x81) directions. */
#define UX_DEVICE_BIDIRECTIONAL_ENDPOINT_SUPPORT

#define UX_MAX_SLAVE_CLASS_DRIVER       1U
#define UX_MAX_SLAVE_INTERFACES         1U
#define UX_SLAVE_REQUEST_CONTROL_MAX_LENGTH 256U
/* Let the data-pump advance 32 high-speed packets per working transfer. */
#define UX_SLAVE_REQUEST_DATA_MAX_LENGTH    16384U
#define UX_PERIODIC_RATE                1000U

/* The generic USBX port uses this small ThreadX-compatible interrupt hook. */
#define TX_INT_DISABLE 1U
static inline unsigned int tx_interrupt_control(unsigned int new_posture)
{
  unsigned int old_posture;

  __asm volatile ("mrs %0, primask" : "=r" (old_posture));
  if (new_posture != 0U)
  {
    __asm volatile ("cpsid i" ::: "memory");
  }
  else
  {
    __asm volatile ("cpsie i" ::: "memory");
  }

  return old_posture;
}

#endif
