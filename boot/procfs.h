#pragma once

#define BOOT_PROCFS 11
struct stat64_32;
extern int procfs_path(const char *);
extern int procfs_stat(const char *, struct stat64_32 *);
extern int procfs_read(uint64_t, size_t *, uint32_t, size_t);
extern int procfs_entries(uint64_t, size_t *, uint32_t, unsigned, int);
extern int boot_nice(proc_t *);
extern proc_t *boot_proc(unsigned, hrtime_t *);
