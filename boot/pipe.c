/* Bounded full-duplex queues for the pre-STREAMS worker. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/poll.h>
#include <sys/fcntl.h>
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
	void *node;
	unsigned readers, writers;
	unsigned head, used, sendbuf, recvbuf;
	uint64_t generation, writable;
	char *chunks[PIPE_CAPACITY / PIPE_CHUNK];
} ends[32], named[16];

/* Named endpoints all share one ring keyed by node identity. An unlink
 * followed by recreation cannot attach to the old open descriptions. */
int
fifo_open(void *node, int flags, struct pipe_end **out)
{
	struct pipe_end *q = NULL;
	for (unsigned i = 0; i < sizeof (named) / sizeof (*named); i++) {
		if (named[i].node == node) {
			q = &named[i];
			break;
		}
		if (!named[i].node)
			q = &named[i];
	}
	if (!q)
		return ENFILE;
	int mode = flags & O_ACCMODE;
	if (mode == O_WRONLY && !q->readers)
		return flags & O_NONBLOCK ? ENXIO : EAGAIN;
	if (mode == O_RDONLY && !q->writers && !(flags & O_NONBLOCK))
		return EAGAIN;
	q->node = node;
	q->peer = q;
	q->readers += mode != O_WRONLY;
	q->writers += mode != O_RDONLY;
	*out = q;
	return 0;
}

void
fifo_close(struct pipe_end *q, int flags)
{
	q->readers -= (flags & O_ACCMODE) != O_WRONLY;
	q->writers -= (flags & O_ACCMODE) != O_RDONLY;
	if (!q->readers && !q->writers)
		pipe_close(q);
}

struct pipe_end *
pipe_pair(int stream)
{
	for (unsigned i = 0; i < ARRAY_SIZE(ends); i += 2) {
		struct pipe_end *a = &ends[i], *b = a + 1;
		if (!a->peer && !b->peer) {
			a->peer = b;
			b->peer = a;
			if (stream) {
				a->sendbuf = b->sendbuf = PIPE_CAPACITY;
				a->recvbuf = b->recvbuf = PIPE_CAPACITY;
			}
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

uint64_t
pipe_generation(struct pipe_end *end, unsigned events)
{
	return ((events & POLLIN) ? end->generation : 0) +
	    ((events & POLLOUT) ? end->writable : 0);
}

/* The physical ring stays fixed when either side changes the high water
 * mark. A shrink never discards unread bytes or invalidates the cursor. */
int
pipe_buffer(struct pipe_end *end, int send, unsigned size)
{
	unsigned *limit = send ? &end->sendbuf : &end->recvbuf;
	if (!size)
		return *limit;
	if (size > PIPE_CAPACITY)
		return -ENOBUFS;
	*limit = size;
	return 0;
}

static unsigned
write_space(struct pipe_end *end)
{
	struct pipe_end *peer = end->peer;
	unsigned limit = end->sendbuf ?
	    MIN(end->sendbuf, peer->recvbuf) : PIPE_CAPACITY;
	return limit > peer->used ? limit - peer->used : 0;
}

int
pipe_ready(struct pipe_end *end)
{
	int ready = end->used ? POLLIN | POLLRDNORM : 0;
	if (end->node && !end->readers)
		return POLLERR;
	if (!end->peer->peer || (end->node && !end->writers))
		return ready | POLLHUP;
	if (write_space(end))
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

static int
transfer(struct pipe_end *end, int write, uint32_t buf, unsigned n, char *dst)
{
	struct pipe_end *peer = end->peer;
	if (!n)
		return 0;
	if (write) {
		if (!peer->peer || (end->node && !end->readers))
			return -EPIPE;
		unsigned space = write_space(end);
		if (!space || (!end->sendbuf && n <= PIPE_BUF && n > space))
			return -EAGAIN;
		n = MIN(n, space);
	} else {
		if (!end->used)
			return peer->peer && (!end->node || end->writers) ? -EAGAIN : 0;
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
		if (dst)
			bcopy(bytes, dst + done, count);
		else if (write ? copyin(arg, bytes, count) : copyout(bytes, arg, count))
			return -EFAULT;
		done += count;
	}
	if (write) {
		if (!q->used)
			q->generation++;
		q->used += n;
	} else {
		/* A write watch can see a fresh edge even if no poll sampled
		 * the full queue before this read made room again. */
		unsigned full = q->peer->peer && !write_space(q->peer);
		q->used -= n;
		if (full && write_space(q->peer))
			q->peer->writable++;
		q->head = q->used ? (q->head + n) % PIPE_CAPACITY : 0;
	}
	return n;
}

int
pipe_io(struct pipe_end *end, int write, uint32_t buf, unsigned n)
{
	return transfer(end, write, buf, n, NULL);
}

int
pipe_copy(struct pipe_end *end, void *dst, unsigned len)
{
	return transfer(end, 0, 0, len, dst);
}
