#pragma once
extern int boot_mode_access(uid_t, gid_t, mode_t, unsigned, int);
extern char boot_cwd[];
extern int boot_absolute(char *);
extern int boot_relative(char *, const char *);
#define ROOT_FS 1
#define USR_FS 8
#define IS_BOOT_FS(dev) ((dev) == ROOT_FS || (dev) == USR_FS)

#define BOOT_MNTTAB "/etc/mnttab"
extern size_t mount_table_size(void);
extern int mount_table_read(size_t *, uint32_t, size_t);
extern int mount_table_ioctl(size_t *, unsigned, uint32_t);

extern int boot_volume(const char *);
extern int boot_open_volume(char *, int);
extern int boot_statfs(uint32_t, int, int);
extern int boot_readlink(ino_t, int, uint32_t, unsigned);
extern int emit_entry(ino_t, size_t, const char *, unsigned, uintptr_t, unsigned, int);
extern int boot_entries(ino_t, size_t *, uint32_t, unsigned, int, int);
