/* User events on a bounded, per-description event port. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/port.h>
#include <sys/port_impl.h>
#include "ports.h"

#define QUEUE_SIZE 32
#define PORT_COUNT 8
static struct event_queue {
	int active;
	unsigned head, count;
	port_event32_t events[QUEUE_SIZE];
} queues[PORT_COUNT];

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
	if (op != PORT_GET)
		return -ENOTSUP;
	if (timeout && ((int32_t)user < 0 || ns >= 1000000000))
		return -EINVAL;
	if (!q->count)
		return timeout && !user && !ns ? -ETIME : -EAGAIN;
	return receive_port(q, arg);
}

int
receive_port(struct event_queue *q, uint32_t arg)
{
	if (copyout(&q->events[q->head], (void *)(uintptr_t)arg, sizeof (port_event32_t)))
		return -EFAULT;
	q->head = (q->head + 1) % QUEUE_SIZE;
	q->count--;
	return 0;
}
