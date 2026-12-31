#pragma once

#define USR_IMAGE "/usr.lgz"
#define USR_DEVICE "/devices/pseudo/lofi@1:disk"
#define LOFI_CONTROL 3
#define LOFI_VOLUME 4

extern int lofi_map(void);
extern int lofi_stat(const char *, struct stat64_32 *);
extern int lofi_ioctl32(unsigned, uint32_t);
extern int lofi_read(uint32_t, void *, unsigned);
extern int boot_backing(uint32_t, void *, unsigned);
extern int lofi_copy(size_t *, uint32_t, unsigned);
