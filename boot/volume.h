#pragma once
#define ROOT_FS 1
#define USR_FS 8
#define IS_BOOT_FS(dev) ((dev) == ROOT_FS || (dev) == USR_FS)

extern int boot_volume(const char *);
extern int boot_open_volume(char *, int);
extern int boot_statfs(uint32_t, int);
extern int boot_entries(ino_t, size_t *, uint32_t, unsigned, int, int);
