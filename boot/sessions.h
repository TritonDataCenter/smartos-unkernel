#pragma once

#define SESSION_DEVICE 12

struct stat64_32;
void session_boot(time_t);
int session_stat(const char *, struct stat64_32 *);
int session_read(size_t *, uint32_t, size_t);
void session_account(hrtime_t);
