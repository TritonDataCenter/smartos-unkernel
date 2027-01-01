/* The libzpool receiver reads one virtual input vnode sequentially.
 * All pool I/O continues to use the original libzpool implementation. */
#include "staging.h"
static struct zvol_query chunk;
static int source_fd = -1;
static u64 cursor;
static void read_request(struct zvol_query *);

int
vn_rdwr(int uio, void *vp, void *addr, long len, long off,
    int x1, int x2, u64 x3, void *x4, long *resid)
{
	if (vp != (void *)&chunk) {
		static __typeof__(&vn_rdwr) real;
		if (!real)
			real = dlsym((void *)-1, "vn_rdwr");
		return real ? real(uio, vp, addr, len, off, x1, x2, x3, x4, resid) : EIO;
	}
	if (!resid)
		return EINVAL;
	*resid = len;
	if (uio || source_fd < 0 || len < 0 || off < 0 || (u64)off != cursor)
		return EIO;
	if (chunk.cookie == chunk.size) {
		chunk.op = ZQ_MORE;
		chunk.error = chunk.cookie = chunk.size = 0;
		/* While the stream producer is waiting for free-space stats,
		 * serve its reads on this import. The input buffer is empty.
		 * Never run a second mutation inside dmu_recv_stream. */
		for (;;) {
			if (ioctl(source_fd, ZVOL_EXCHANGE, &chunk))
				return EIO;
			chunk.op &= ~ZQ_RW;
			if (chunk.op == ZQ_MORE)
				break;
			read_request(&chunk);
		}
		if (chunk.error || chunk.cookie || chunk.size > sizeof (chunk.packed))
			return EIO;
	}
	u64 n = chunk.size - chunk.cookie;
	if (n > (u64)len)
		n = len;
	__builtin_memcpy(addr, chunk.packed + chunk.cookie, n);
	chunk.cookie += n;
	cursor += n;
	*resid -= n;
	return 0;
}

static int
receive_request(struct zvol_query *q, int fd)
{
	extern int receive_stream(struct zvol_query *, void *, int);
	if (q->name[sizeof (q->name) - 1] || strncmp(q->name, POOL "/", sizeof (POOL)) ||
	    !strncmp(q->name, POOL "/.zfs@", sizeof (POOL "/.zfs@") - 1))
		return EINVAL;
	char *at = strchr(q->name, '@');
	if (!at || zfs_component_namecheck(at + 1, 0, 0))
		return EINVAL;
	*at = 0;
	int staged = staged_image(q->name);
	*at = '@';
	if (!staged && snapshot_name(q->name))
		return EINVAL;
	source_fd = fd;
	chunk.size = chunk.cookie = 0;
	cursor = q->size;
	int error = receive_stream(q, &chunk, staged);
	source_fd = -1;
	q->cookie = cursor - q->size;
	return error;
}
