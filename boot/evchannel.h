#pragma once

#define BOOT_SYSEVENT 104
struct boot_channel;
struct boot_door;
struct stat64_32;
int evchannel_stat(const char *, struct stat64_32 *);
int evchannel_ioctl(struct boot_channel **, unsigned, uint32_t);
void evchannel_close(struct boot_channel **);
int evchannel_publish(struct boot_door *, const char *, uint32_t);
void evchannel_revoke(struct boot_door *);
