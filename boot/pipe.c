/* Bounded full-duplex queues for the pre-STREAMS worker. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/poll.h>
#include <sys/sysmacros.h>
#include <sys/vmem.h>
#include <vm/seg_kmem.h>
#include "pipe.h"

/* The child may finish writing before its reader runs. Back each ring
 * with pages on demand so short writes do not reserve its full capacity. */
#define PIPE_CHUNK (16 * 1024)
#define PIPE_CAPACITY (1024 * 1024)

static struct pipe_end {
	struct pipe_end *peer;
	unsigned head, used;
	char *chunks[PIPE_CAPACITY / PIPE_CHUNK];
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

/* A pair owns its slot until both ends close. Both ends report the
 * same inode, distinct from every other pipe in a shell pipeline. */
unsigned
pipe_inode(struct pipe_end *end)
{
	return 1 + (end - ends) / 2;
}

int
pipe_ready(struct pipe_end *end)
{
	int ready = end->used ? POLLIN | POLLRDNORM : 0;
	if (!end->peer->peer)
		return ready | POLLHUP;
	if (end->peer->used < PIPE_CAPACITY)
		ready |= POLLOUT;
	return ready;
}

void
pipe_close(struct pipe_end *end)
{
	for (unsigned i = 0; i < PIPE_CAPACITY / PIPE_CHUNK; i++)
		if (end->chunks[i])
			vmem_free(heap_arena, end->chunks[i], PIPE_CHUNK);
	bzero(end, sizeof (*end));
}

int
pipe_io(struct pipe_end *end, int write, uint32_t buf, unsigned n)
{
	struct pipe_end *peer = end->peer;
	if (!n)
		return 0;
	if (write) {
		if (!peer->peer)
			return -EPIPE;
		unsigned space = PIPE_CAPACITY - peer->used;
		if (!space || (n <= PIPE_BUF && n > space))
			return -EAGAIN;
		n = MIN(n, space);
	} else {
		if (!end->used)
			return peer->peer ? -EAGAIN : 0;
		n = MIN(n, end->used);
	}
	if ((uint64_t)buf + n > (1ULL << 32))
		return -EFAULT;

	/* Do not advance either cursor on a fault across a chunk boundary. */
	struct pipe_end *q = write ? peer : end;
	unsigned pos = q->head + (write ? q->used : 0);
	for (unsigned done = 0; done < n; ) {
		unsigned offset = (pos + done) % PIPE_CAPACITY;
		unsigned idx = offset / PIPE_CHUNK, within = offset % PIPE_CHUNK;
		unsigned count = MIN(n - done, PIPE_CHUNK - within);
		void *arg = (void *)(uintptr_t)(buf + done);
		if (write && !q->chunks[idx]) {
			q->chunks[idx] = vmem_alloc(heap_arena, PIPE_CHUNK, VM_NOSLEEP);
			if (!q->chunks[idx])
				return -ENOMEM;
		}
		char *bytes = q->chunks[idx] + within;
		if (write ? copyin(arg, bytes, count) : copyout(bytes, arg, count))
			return -EFAULT;
		done += count;
	}
	if (write) {
		q->used += n;
	} else {
		q->used -= n;
		q->head = q->used ? (q->head + n) % PIPE_CAPACITY : 0;
	}
	return n;
}
