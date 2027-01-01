#pragma once
#include <sys/stat.h>

typedef struct ramfile ramfile_t;
int ram_enable_repository(void);
int ram_var_dir(const char *);
#define IMGADM "/var/imgadm"
#define IMAGES IMGADM "/images"
#define BOOT_TMPFS 13
#define BOOT_RUNFS 14
int ram_mount(const char *);
int ram_mounted(const char *);
int ram_symlink(const char *, const char *);
const char *ram_link_target(const char *);
int ram_truncate(ramfile_t *, uint32_t);
int ram_statfs(uint32_t, unsigned, int);
int ram_touch(ramfile_t *, uint32_t);
int ram_chown(ramfile_t *, uint32_t, uint32_t);
int ram_chmod(ramfile_t *, uint32_t);
int ram_setattr(const char *, int, uint32_t, uint32_t);
int ram_config_write(const char *, int);
int ram_mkfifo(const char *, int);
int ram_path(const char *);
int ram_open(const char *, int, int, ramfile_t **);
void ram_close(ramfile_t *);
int ram_rmdir(const char *);
int ram_entries(const char *, ino_t, size_t *, uint32_t, unsigned, int);
int ram_remove(const char *, const char *);
int ram_copy(ramfile_t *, size_t *, void *, size_t);
int ram_read(ramfile_t *, size_t *, uint32_t, size_t, size_t *);
int ram_io(ramfile_t *, int, size_t *, uint32_t, size_t);
int ram_stat(const char *, ramfile_t *, struct stat64_32 *);
