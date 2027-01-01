#pragma once
struct zvol_query;
extern int zvol_query(struct zvol_query *);
extern int zvol_active(void);
extern int zvol_writer(void);
extern int zvol_mutate(struct zvol_query *);
#define DISK_DIR 24
#define DISK_NAME "c0t0d0"
extern int zvol_command(const char *);
extern int disk_directory(const char *);

extern int disk_stat(const char *, struct stat64_32 *);
extern int disk_ioctl(unsigned, uint32_t);
extern int disk_flush(void);
extern int disk_io(int, size_t *, uint32_t, unsigned);
