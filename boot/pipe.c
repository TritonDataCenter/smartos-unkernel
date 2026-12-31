/* Small full-duplex queues for the pre-STREAMS worker. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/poll.h>
#include "pipe.h"

static struct pipe_end {
	struct pipe_end *peer;
	unsigned used;
	char bytes[4096];
} ends[16];

struct pipe_end *
pipe_pair(void)
{
	for (unsigned i = 0; i < 16; i += 2) {
		struct pipe_end *a = &ends[i], *b = a + 1;
		if (!a->peer && !b->peer) {
			a->peer = b;
			b->peer = a;
			return a;
		}
	}
	return NULL;
}

struct pipe_end *
pipe_peer(struct pipe_end *end)
{
	return end->peer;
}

int
pipe_ready(struct pipe_end *end)
{
	int ready = end->used ? POLLIN | POLLRDNORM : 0;
	if (!end->peer->peer)
		return ready | POLLHUP;
	if (end->peer->used < sizeof (end->peer->bytes))
		ready |= POLLOUT;
	return ready;
}

void
pipe_close(struct pipe_end *end)
{
	end->peer = NULL;
	end->used = 0;
}

int
pipe_io(struct pipe_end *end, int write, uint32_t buf, unsigned n)
{
	void *arg = (void *)(uintptr_t)buf;
	struct pipe_end *peer = end->peer;
	if (!n)
		return 0;
	if (write) {
		if (!peer->peer)
			return -EPIPE;
		unsigned space = sizeof (peer->bytes) - peer->used;
		if (!space || (n <= sizeof (peer->bytes) && n > space))
			return -EAGAIN;
		if (n > space)
			n = space;
		if (copyin(arg, peer->bytes + peer->used, n))
			return -EFAULT;
		peer->used += n;
	} else {
		if (!end->used)
			return peer->peer ? -EAGAIN : 0;
		if (n > end->used)
			n = end->used;
		if (copyout(end->bytes, arg, n))
			return -EFAULT;
		end->used -= n;
		for (unsigned i = 0; i < end->used; i++)
			end->bytes[i] = end->bytes[n + i];
	}
	return n;
}
