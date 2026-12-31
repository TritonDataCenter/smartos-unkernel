#pragma once

#define BOOT_NFDS 256
#define NLWP_BOOT 8
#define BOOT_FORK_DEPTH 3

extern unsigned boot_depth;
extern void lwp_start(void);
extern void lwp_reset(void);

__attribute__((import_module("host"), import_name("stop"), noreturn))
extern void host_stop(void);
__attribute__((import_module("host"), import_name("report")))
extern void report(unsigned, unsigned, unsigned);

extern unsigned use_archive;
extern void read_archive(void);
