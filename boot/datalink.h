#pragma once
#define DLD_CONTROL 5
struct stat64_32;
int datalink_stat(const char *, struct stat64_32 *);
int datalink_ioctl(unsigned, uint32_t);
void datalink_exit(void);
