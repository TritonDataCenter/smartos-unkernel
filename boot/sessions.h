#pragma once

#define SESSION_DEVICE 12
#define TZSYNC_INO 2
extern const unsigned char tzsync_page[];
int tzsync_fd(unsigned);

struct stat64_32;
void session_boot(time_t);
uint32_t session_boot_time(void);
int session_stat(const char *, struct stat64_32 *);
int session_read(int, size_t *, uint32_t, size_t);
void session_account(hrtime_t);
int session_load(uint32_t, int);
