#pragma once

#include "limits.h"
#define BOOT_RANDOM 7
#define BOOT_NFDS 256
#define BOOT_SHELL_CHILDREN 12
#define BOOT_CHILDREN (BOOT_SHELL_CHILDREN + 12)
extern unsigned boot_child_limit;

extern unsigned boot_slot;
extern int signal_launcher(void);
extern void lwp_start(void);
extern void lwp_reset(void);

__attribute__((import_module("host"), import_name("stop"), noreturn))
extern void host_stop(void);
__attribute__((import_module("host"), import_name("report")))
extern void report(unsigned, unsigned long long, unsigned long long);

extern unsigned use_archive;
extern void read_archive(void);
