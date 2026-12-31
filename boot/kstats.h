#pragma once
#define BOOT_KSTAT 8
struct stat64_32;
int kstats_stat(const char *, struct stat64_32 *);
int kstats_ioctl(unsigned, uint32_t);
