/* User events and one-shot pipe and file notifications on a bounded event port. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/port.h>
#include <sys/port_impl.h>
#include <sys/poll.h>
#include "host.h"
#include "pipe.h"
#include "ports.h"

#define QUEUE_SIZE 32
#define PORT_COUNT 8
struct watch {
	struct pipe_end *pipe;
	unsigned owner, fd, events, cookie;
};

static struct event_queue {
	struct watch watches[QUEUE_SIZE];
	int active;
	unsigned head, count;
	port_event32_t events[QUEUE_SIZE];
} queues[PORT_COUNT];

/* Fork shares the queue but a descriptor watch belongs to its creator. */
static struct watch *
watch_fd(struct event_queue *q, unsigned fd)
{
	struct watch *free = NULL;
	for (unsigned i = 0; i < QUEUE_SIZE; i++) {
		struct watch *w = &q->watches[i];
		if (!w->pipe)
			free = w;
		else if (w->owner == boot_slot && w->fd == fd)
			return w;
	}
	return free;
}

void
forget_pipe_fd(unsigned fd)
{
	for (unsigned i = 0; i < PORT_COUNT; i++) {
		struct watch *w = watch_fd(&queues[i], fd);
		if (w)
			w->pipe = NULL;
	}
}

/* A child runs to its next stop before its parent can poll again. */
static void
collect_pipes(struct event_queue *q)
{
	for (unsigned i = 0; i < QUEUE_SIZE && q->count < QUEUE_SIZE; i++) {
		struct watch *w = &q->watches[i];
		if (!w->pipe || w->owner != boot_slot)
			continue;
		int bits = pipe_ready(w->pipe) & (w->events | POLLHUP);
		if (!bits)
			continue;
		unsigned tail = (q->head + q->count++) % QUEUE_SIZE;
		q->events[tail] = (port_event32_t){ .portev_source = PORT_SOURCE_FD,
		    .portev_events = bits, .portev_object = w->fd, .portev_user = w->cookie };
		w->pipe = NULL;
	}
}

int
port_ready(struct event_queue *q)
{
	collect_pipes(q);
	return q->count || pending_port_files(q);
}

void
close_port(struct event_queue *q)
{
	wake_port(q, 1);
	bzero(q, sizeof (*q));
}

__attribute__((export_name("portCall")))
int
port_call(unsigned op, unsigned fd, uint32_t arg, uint32_t user, uint32_t ns, uint32_t timeout)
{
	if (op == (PORT_SYS_NOPORT | PORT_CREATE)) {
		if (fd)
			return -EINVAL;
		for (unsigned i = 0; i < PORT_COUNT; i++) {
			if (queues[i].active)
				continue;
			int result = new_port_fd(&queues[i], i + 1);
			if (result >= 0)
				queues[i].active = 1;
			return result;
		}
		return -EAGAIN;
	}
	struct event_queue *q = fd_port(fd);
	if (!q)
		return -EBADF;
	if (op == PORT_SEND) {
		if (q->count == QUEUE_SIZE)
			return -EAGAIN;
		unsigned tail = (q->head + q->count++) % QUEUE_SIZE;
		q->events[tail] = (port_event32_t){
			.portev_events = arg, .portev_source = PORT_SOURCE_USER,
			.portev_user = user
		};
		wake_port(q, 0);
		return 0;
	}
	if (op == PORT_ASSOCIATE || op == PORT_DISSOCIATE) {
		if (arg == PORT_SOURCE_FILE)
			return port_file_call(q, op, user, ns, timeout);
		if (arg != PORT_SOURCE_FD || !fd_pipe(user))
			return -ENOTSUP;
		struct watch *w = watch_fd(q, user);
		if (op == PORT_DISSOCIATE) {
			if (!w || !w->pipe)
				return -ENOENT;
			w->pipe = NULL;
		} else {
			if (!w)
				return -EAGAIN;
			*w = (struct watch){ fd_pipe(user), boot_slot, user, ns, timeout };
		}
		return 0;
	}
	if (op != PORT_GET && op != PORT_GETN)
		return -ENOTSUP;
	collect_pipes(q);
	unsigned count = q->count + pending_port_files(q);
	if (op == PORT_GETN) {
		if (!user || ns > user)
			return -EINVAL;
		if (timeout) {
			int32_t t[2];
			if (copyin((void *)(uintptr_t)timeout, t, sizeof (t)))
				return -EFAULT;
			if (t[0] < 0 || t[1] < 0 || t[1] >= NANOSEC)
				return -EINVAL;
			if (!count && ns && !t[0] && !t[1])
				return -ETIME;
		}
		if (count < ns)
			return -EAGAIN;
		unsigned n = count < user ? count : user;
		if ((uint64_t)arg + n * sizeof (port_event32_t) > (1ULL << 32))
			return -EFAULT;
		for (unsigned i = 0; i < n; i++) {
			int rc = receive_port(q, arg + i * sizeof (port_event32_t));
			if (rc)
				return i ? (int)i : rc;
		}
		return n;
	}
	if (timeout && ((int32_t)user < 0 || ns >= 1000000000))
		return -EINVAL;
	if (!count)
		return timeout && !user && !ns ? -ETIME : -EAGAIN;
	return receive_port(q, arg);
}

int
receive_port(struct event_queue *q, uint32_t arg)
{
	if (!q->count)
		return receive_port_file(q, arg);
	if (copyout(&q->events[q->head], (void *)(uintptr_t)arg, sizeof (port_event32_t)))
		return -EFAULT;
	q->head = (q->head + 1) % QUEUE_SIZE;
	q->count--;
	return 0;
}
