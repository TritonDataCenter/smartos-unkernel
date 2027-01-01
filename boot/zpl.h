#pragma once
#define ZPL_FS 25
#define ZPL_DIR 26
#define ZPL_ROOT "/zones"
#define ZPL_IMAGES ZPL_ROOT "/.imgadm"
#define ZPL_CHILD_DEV 128
#define ZPL_CHILDREN 16
#define ZPL_PATH_MAX 256
#define ZPL_ROW_MAX (2 * ZPL_PATH_MAX + 16)
#define ZPL_SNAPSHOT_DEV 65536U
#define IS_ZPL(dev) ((dev) == ZPL_FS || \
    ((dev) >= ZPL_CHILD_DEV && (dev) < ZPL_CHILD_DEV + ZPL_CHILDREN) || \
    ((dev) >= ZPL_SNAPSHOT_DEV && (dev) < 262144U))
#define ZPL_NODE 0x7ffffff0

extern int zpl_present(void);
extern int zpl_mounted(void);
extern int zpl_readonly(void);
extern int zpl_path(const char *);
extern int zpl_normalize(char *, int, unsigned);
extern int zpl_change(const char *, int, const char *);
extern int zpl_mount(const char *, const char *, unsigned);
extern int zpl_directory(int);
extern int zpl_busy(const char *);
extern int zpl_cwd_busy(const char *);
extern int zpl_within(const char *, const char *);
extern unsigned zpl_child_count(void);
extern unsigned zpl_prefix(const char *);
extern unsigned zpl_image_prefix(const char *);
extern unsigned zpl_device(const char *);
extern int zpl_ro(const char *);
extern int zpl_child_mount(const char *, const char *, unsigned, int);
extern int zpl_child_unmount(const char *);
extern int zpl_mkdir(const char *, unsigned);
extern void zpl_restore_children(void);
extern size_t zpl_mount_rows(char *);
extern int zpl_stat(const char *, struct stat64_32 *);
extern int zpl_readlink(const char *, uint32_t, unsigned);
extern int zpl_access(const char *, const struct stat64_32 *, unsigned, int);
extern int zpl_statfs(const char *, uint32_t, int);
extern int zpl_open(const char *, unsigned, unsigned, struct stat64_32 *);
extern int zpl_io(const char *, ino_t, int, int, size_t *, uint32_t, unsigned);
extern int zpl_entries(const char *, ino_t, size_t *, uint32_t, unsigned, int);
extern int zpl_fchmod(const char *, ino_t, unsigned);
extern int zpl_truncate(const char *, ino_t, int, uint32_t);
