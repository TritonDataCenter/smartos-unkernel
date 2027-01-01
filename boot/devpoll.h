#pragma once
struct description;
struct devpoll;
struct stat64_32;
struct devpoll_wait {
	struct devpoll *poll;
	uint32_t id, out;
	unsigned limit;
	int remote;
	hrtime_t deadline;
};
struct devpoll *sleeping_listener(void);
int devpoll_socket(struct devpoll *, int);
int devpoll_ready(struct devpoll *);
int watched_socket(struct description *, int);
int devpoll_pending(struct devpoll_wait *);
int devpoll_arm(struct devpoll_wait *, unsigned, uint32_t);
struct devpoll *fd_devpoll(unsigned);
int devpoll_source(unsigned, unsigned, struct description **);
unsigned devpoll_events(struct description *, unsigned, uint64_t *, int *);
struct devpoll *devpoll_open(void);
int devpoll_stat(const char *, struct stat64_32 *);
int devpoll_call(struct devpoll *, int, uint32_t, uint32_t);
void devpoll_close(struct devpoll *);
void devpoll_consumed(struct description *);
void devpoll_forget(struct description *);
