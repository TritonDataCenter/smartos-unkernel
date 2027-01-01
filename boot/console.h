#pragma once

/* Slot zero is the boot console. Each additional console exposes a
 * canonical line input and an independent slave in the guest. */
#define BOOT_ZERO 103
#define BOOT_SAD 105
int console_validate(unsigned, uint32_t);
#define BOOT_TERMINALS 4
#define TERMINAL_DEV(i) ((i) ? ((31u << 18) | (i)) : 1u)
#define TERMINAL_SLAVE(dev) (((dev) >> 18) == 31)
#define TERMINAL_ALIAS (30u << 18)
extern unsigned boot_terminal(void);
extern unsigned terminal_device(proc_t *);
extern const char *terminal_name(void);
extern void session_end(void);
