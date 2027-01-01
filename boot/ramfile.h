#pragma once
#include <sys/stat.h>

typedef struct ramfile ramfile_t;
int ram_touch(ramfile_t *, uint32_t);
int ram_chmod(ramfile_t *, uint32_t);
int ram_setattr(const char *, int, uint32_t, uint32_t);
int ram_path(const char *);
int ram_open(const char *, int, int, ramfile_t **);
void ram_close(ramfile_t *);
int ram_remove(const char *, const char *);
int ram_io(ramfile_t *, int, size_t *, uint32_t, size_t);
int ram_stat(const char *, ramfile_t *, struct stat64_32 *);
