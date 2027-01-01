#pragma once
#include <sys/stat.h>

struct endpoint;
int boot_ct_file(const char *, int, struct stat64_32 *, struct endpoint **);
void boot_ct_close(struct endpoint *);
int boot_ct_ioctl(struct endpoint *, unsigned, uint32_t);
void boot_ct_fork(unsigned);
void boot_ct_exec(void);
void boot_ct_exit(void);
void boot_ct_lwp(unsigned);
void boot_ct_lwp_exit(unsigned);

ctid_t boot_ct_member(proc_t *);
void boot_ct_depart(int);
void boot_event_post(pid_t, ctid_t, unsigned, unsigned, int);
int boot_event_read(unsigned, uint64_t *, void *);
int boot_event_ack(ctid_t, void *);
