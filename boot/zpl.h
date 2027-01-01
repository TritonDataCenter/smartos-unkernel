#pragma once
#define ZPL_FS 25
#define ZPL_DIR 26
#define ZPL_ROOT "/zones"
#define ZPL_NODE 0x7ffffff0

extern int zpl_present(void);
extern int zpl_mounted(void);
extern int zpl_readonly(void);
extern int zpl_path(const char *);
extern void zpl_normalize(char *);
extern int zpl_mount(const char *, const char *, unsigned);
extern int zpl_directory(int);
extern int zpl_busy(void);
extern int zpl_cwd_busy(void);
extern int zpl_stat(const char *, struct stat64_32 *);
extern int zpl_access(const struct stat64_32 *, unsigned, int);
extern int zpl_statfs(uint32_t, int);
extern int zpl_open(const char *, unsigned, unsigned, struct stat64_32 *);
extern int zpl_io(const char *, ino_t, int, int, size_t *, uint32_t, unsigned);
extern int zpl_entries(const char *, ino_t, size_t *, uint32_t, unsigned, int);
extern int zpl_truncate(const char *, ino_t, int, uint32_t);
