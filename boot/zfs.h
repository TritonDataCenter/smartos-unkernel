#pragma once
#define BOOT_ZFS 102

extern int boot_zfs_stat(const char *, struct stat64_32 *);
extern int boot_zfs_ioctl(unsigned, uint32_t);
extern void boot_spa_init(void);
