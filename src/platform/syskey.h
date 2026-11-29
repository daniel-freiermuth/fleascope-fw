// *** syskey.h *******************************************************

// System unlock/lock (SYSKEY) and software reset. Macros, not functions:
// flash_upgrade_ram() runs from RAM after flash is erased and must not call
// into flash. The two keys must be written in this order with no other
// SYSKEY access in between; the leading 0 restarts the unlock sequence.
// NVMKEY uses the same keys (see NVMKEY_UNLOCK() in flash.c).
#define UNLOCK_KEY1  0xAA996655
#define UNLOCK_KEY2  0x556699AA
#define SYSKEY_UNLOCK()  do { SYSKEY = 0; SYSKEY = UNLOCK_KEY1; SYSKEY = UNLOCK_KEY2; } while (0)
#define SYSKEY_LOCK()  do { SYSKEY = 0x33333333; } while (0)

// reading RSWRST after setting SWRST triggers the reset
#define SOFTWARE_RESET()  do { SYSKEY_UNLOCK(); RSWRSTSET = _RSWRST_SWRST_MASK; for (;;) { (void)RSWRST; } } while (0)
