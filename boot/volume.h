#pragma once
extern char boot_cwd[];
extern int boot_absolute(char *);
#define ROOT_FS 1
#define USR_FS 8
#define IS_BOOT_FS(dev) ((dev) == ROOT_FS || (dev) == USR_FS)

extern int boot_volume(const char *);
extern int boot_open_volume(char *, int);
extern int boot_statfs(uint32_t, int, int);
extern int boot_readlink(ino_t, int, uint32_t, unsigned);
extern int boot_entries(ino_t, size_t *, uint32_t, unsigned, int, int);
