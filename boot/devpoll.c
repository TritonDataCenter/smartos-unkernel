/* The subset of /dev/poll used by libc epoll and eventfd wakeups. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/devpoll.h>
#include <sys/epoll.h>
#include "devpoll.h"

#define DEVPOLL_DEVICE 9
#define WATCHES 32

struct watch {
	struct description *file;
	int fd;
	unsigned events;
	uint64_t token, seen;
	unsigned prior;
};

static struct devpoll {
	unsigned active, epoll, first;
	struct watch watch[WATCHES];
} polls[8];

int
devpoll_stat(const char *path, struct stat64_32 *st)
{
	if (strcmp(path, "/dev/poll"))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = DEVPOLL_DEVICE;
	st->st_mode = S_IFCHR | 0666;
	st->st_nlink = 1;
	return 1;
}

struct devpoll *
devpoll_open(void)
{
	for (unsigned i = 0; i < ARRAY_SIZE(polls); i++) {
		if (polls[i].active)
			continue;
		static unsigned next;
		polls[i].active = ++next;
		if (!next)
			polls[i].active = ++next;
		return &polls[i];
	}
	return NULL;
}

void
devpoll_close(struct devpoll *p)
{
	bzero(p, sizeof (*p));
}

void
devpoll_forget(struct description *file)
{
	for (unsigned i = 0; i < ARRAY_SIZE(polls); i++) {
		if (!polls[i].active)
			continue;
		for (unsigned j = 0; j < WATCHES; j++)
			if (polls[i].watch[j].file == file)
				polls[i].watch[j].file = NULL;
	}
}

/* Reads, writes and accept may drain readiness and refill it before
 * the next DP_POLL. Re-arm only bits that actually went inactive. */
void
devpoll_consumed(struct description *file)
{
	int remote = 0;
	uint64_t generation;
	unsigned events = 0;
	int sampled = 0;
	for (unsigned i = 0; i < ARRAY_SIZE(polls); i++) {
		if (!polls[i].active)
			continue;
		for (unsigned j = 0; j < WATCHES; j++) {
			struct watch *w = &polls[i].watch[j];
			if (w->file != file || !(w->events & POLLET) || !w->prior)
				continue;
			if (!sampled) {
				events = devpoll_events(file, w->events, &generation, &remote);
				if (events & POLLRDHUP)
					events = (events & ~POLLRDHUP) | EPOLLRDHUP;
				sampled = 1;
			}
			w->prior &= events;
		}
	}
}

/* libc maps ADD and DEL to one record, MOD to remove then re-add. */
static int
control(struct devpoll *p, uint32_t addr, unsigned bytes)
{
	dvpoll_epollfd_t entries[2];
	if (bytes != sizeof (*entries) && bytes != sizeof (entries))
		return -EINVAL;
	if (copyin((void *)(uintptr_t)addr, entries, bytes))
		return -EFAULT;
	int modify = bytes == sizeof (entries);
	int fd = entries[0].dpep_pollfd.fd;
	unsigned events = entries[modify].dpep_pollfd.events;
	if (modify && (entries[0].dpep_pollfd.events != POLLREMOVE ||
	    fd != entries[1].dpep_pollfd.fd || events == POLLREMOVE))
		return -EINVAL;
	struct description *file = NULL;
	int err = devpoll_source(fd, events, &file);
	if (err)
		return err;
	struct watch *empty = NULL, *match = NULL;
	for (unsigned i = 0; i < WATCHES; i++) {
		struct watch *w = &p->watch[i];
		if (!w->file && !empty)
			empty = w;
		if (w->file == file && w->fd == fd)
			match = w;
	}
	if (events == POLLREMOVE || modify) {
		if (!match)
			return -ENOENT;
		if (!modify) {
			match->file = NULL;
			return bytes;
		}
	} else if (match) {
		return -EEXIST;
	}
	if (events & ~(POLLIN | POLLOUT | POLLET | POLLRDHUP))
		return -ENOTSUP;
	if (!match && !empty)
		return -ENOSPC;
	*(match ? match : empty) = (struct watch){
		.file = file, .fd = fd, .events = events,
		.token = entries[modify].dpep_data
	};
	return bytes;
}

static int
prepare(struct devpoll_wait *wait, struct devpoll *p, uint32_t addr)
{
	dvpoll_t args;
	if (curproc->p_model == DATAMODEL_LP64) {
		if (copyin((void *)(uintptr_t)addr, &args, sizeof (args)))
			return -EFAULT;
	} else {
		dvpoll32_t a;
		if (copyin((void *)(uintptr_t)addr, &a, sizeof (a)))
			return -EFAULT;
		args.dp_fds = (void *)(uintptr_t)a.dp_fds;
		args.dp_nfds = a.dp_nfds;
		args.dp_timeout = a.dp_timeout;
	}
	if (!args.dp_nfds)
		return -EINVAL;
	if ((uintptr_t)args.dp_fds > UINT32_MAX)
		return -EFAULT;
	*wait = (struct devpoll_wait){
		.poll = p, .id = p->active, .out = (uintptr_t)args.dp_fds,
		.limit = MIN(args.dp_nfds, WATCHES),
		.deadline = args.dp_timeout < 0 ? INT64_MAX :
		    gethrtime() + (hrtime_t)args.dp_timeout * 1000000
	};
	return 0;
}

int
devpoll_arm(struct devpoll_wait *wait, unsigned fd, uint32_t addr)
{
	struct devpoll *p = fd_devpoll(fd);
	return p && p->epoll ? prepare(wait, p, addr) : -EBADF;
}

int
devpoll_socket(struct devpoll *p, int streams)
{
	for (unsigned i = 0; i < WATCHES; i++)
		if (p->watch[i].file && (p->watch[i].events & POLLIN) &&
		    watched_socket(p->watch[i].file, streams))
			return 1;
	return 0;
}

static unsigned
watch_events(struct watch *w, uint64_t *generation, int *remote)
{
	unsigned events = devpoll_events(w->file, w->events, generation, remote) &
	    (w->events | POLLHUP | POLLERR);
	if (events & POLLRDHUP)
		events = (events & ~POLLRDHUP) | EPOLLRDHUP;
	w->prior &= events;
	if ((w->events & POLLET) && w->seen == *generation && !(events & ~w->prior))
		return 0;
	return events;
}

int
devpoll_ready(struct devpoll *p)
{
	uint64_t gen;
	int remote = 0;
	for (unsigned i = 0; i < WATCHES; i++)
		if (p->watch[i].file && watch_events(&p->watch[i], &gen, &remote))
			return 1;
	return 0;
}

int
devpoll_pending(struct devpoll_wait *wait)
{
	struct devpoll *p = wait->poll;
	if (p->active != wait->id)
		return -EBADF;
	epoll_event_t list[WATCHES];
	_Static_assert(sizeof (epoll_event_t) == 12, "packed epoll events");
	struct watch *ready[WATCHES];
	uint64_t generations[WATCHES];
	unsigned n = 0;
	wait->remote = 0;
	for (unsigned i = 0; i < WATCHES && n < wait->limit; i++) {
		struct watch *w = &p->watch[(p->first + i) % WATCHES];
		if (!w->file)
			continue;
		unsigned events = watch_events(w, &generations[n], &wait->remote);
		if (!events)
			continue;
		list[n].events = events;
		list[n].data.u64 = w->token;
		ready[n++] = w;
	}
	if (!n)
		return wait->deadline > gethrtime() ? -EAGAIN : 0;
	if (copyout(list, (void *)(uintptr_t)wait->out, n * sizeof (*list)))
		return -EFAULT;
	for (unsigned i = 0; i < n; i++) {
		ready[i]->seen = generations[i];
		ready[i]->prior = list[i].events;
	}
	/* Rotate past the last returned fd when the caller's buffer is full. */
	p->first = (ready[n - 1] - p->watch + 1) % WATCHES;
	return n;
}

int
devpoll_call(struct devpoll *p, int op, uint32_t arg, uint32_t size)
{
	if (op == SYS_ioctl && arg == DP_EPOLLCOMPAT) {
		p->epoll = 1;
		return 0;
	}
	if (!p->epoll)
		return -ENOTSUP;
	if (op == SYS_write)
		return control(p, arg, size);
	if (op == SYS_ioctl && arg == DP_POLL) {
		struct devpoll_wait wait;
		int err = prepare(&wait, p, size);
		return err ? err : devpoll_pending(&wait);
	}
	return -ENOTSUP;
}
