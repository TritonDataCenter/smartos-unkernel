/* IPv4 streams. The worker owns nonlocal transport queues. Only kernel
 * buffers, never guest pointers, cross the synchronous host boundary. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/fcntl.h>
#include <sys/errno.h>
#include <sys/filio.h>
#include <sys/poll.h>
#include <sys/uio.h>
#include <sys/limits.h>
#include "tcp.h"

enum { ENABLED, CONNECT, SEND, PEEK, CONSUME, EVENTS, ERROR_STATUS, CLOSE, CONNECT_NAME };
extern const char *dns_name(uint32_t);
__attribute__((import_module("host"), import_name("tcp")))
extern int transport(unsigned, unsigned, const void *, unsigned);
static unsigned next_id;
static unsigned char data[16384];

int tcp_enabled(void) { return transport(ENABLED, 0, NULL, 0); }

int
tcp_events(struct tcp_stream *s)
{
	if (s->local)
		return local_tcp_events(s->local);
	if (!s->id)
		return POLLHUP;
	int ev = transport(EVENTS, s->id, NULL, 0);
	return (ev & POLLIN) ? ev | POLLRDNORM : ev;
}

void
tcp_close(struct tcp_stream *s)
{
	if (s->local)
		local_tcp_close(s->local);
	if (s->id)
		(void) transport(CLOSE, s->id, NULL, 0);
}

static int
address_call(struct tcp_stream *s, int op, uint32_t ptr, unsigned len)
{
	struct sockaddr_in a;
	if (s->peer.sin_port || local_tcp_listener(s->local))
		return -EISCONN;
	if (len < sizeof (a))
		return -EINVAL;
	if (copyin((void *)(uintptr_t)ptr, &a, sizeof (a)))
		return -EFAULT;
	if (a.sin_family != AF_INET)
		return -EAFNOSUPPORT;
	if (op == SYS_bind)
		return local_tcp_bind(s, &a);
	uint32_t ip = __builtin_bswap32(a.sin_addr.s_addr);
	if (ip == 0x7f000001 && a.sin_port)
		return local_tcp_connect(s, a.sin_port);
	if (s->local || !tcp_enabled())
		return -ENETUNREACH;
	if (!a.sin_port || !(ip >> 24) || ip >> 24 == 127 || ip >> 24 >= 224 ||
	    (ip >> 16) == 0xa9fe)
		return -ENETUNREACH;
	if (next_id == UINT32_MAX)
		return -ENOBUFS;
	const char *name = dns_name(a.sin_addr.s_addr);
	if (!name && (ip >> 17) == (0xc6120000U >> 17))
		return -ENETUNREACH;
	next_id++;
	int rc = name ? transport(CONNECT_NAME, next_id, name, __builtin_bswap16(a.sin_port)) :
	    transport(CONNECT, next_id, &a, sizeof (a));
	if (rc)
		return rc;
	s->peer = a;
	s->id = next_id;
	return 0;
}

int
tcp_result(const void *src, unsigned size, uint32_t ptr, uint32_t lenptr)
{
	unsigned cap;
	void *length = (void *)(uintptr_t)lenptr;
	if (copyin(length, &cap, sizeof (cap)) ||
	    copyout(src, (void *)(uintptr_t)ptr, MIN(size, cap)) ||
	    copyout(&size, length, sizeof (size)))
		return -EFAULT;
	return 0;
}

/* A stream may accept only a prefix. A retry must never replay bytes
 * already sent when a later vector faults or hits relay backpressure. */
static int
tcp_writev(struct tcp_stream *s, int *access, uint32_t ptr, unsigned count)
{
	if (count == 0 || count > IOV_MAX)
		return -EINVAL;
	int wide = curproc->p_model == DATAMODEL_LP64;
	uint64_t total = 0;
	static struct { uint32_t base, len; } iov[IOV_MAX];
	for (unsigned i = 0; i < count; i++) {
		iovec_t v;
		if (wide) {
			if (copyin((void *)(uintptr_t)ptr, &v, sizeof (v)))
				return -EFAULT;
			ptr += sizeof (v);
		} else {
			iovec32_t a;
			if (copyin((void *)(uintptr_t)ptr, &a, sizeof (a)))
				return -EFAULT;
			v.iov_base = (caddr_t)(uintptr_t)a.iov_base;
			v.iov_len = a.iov_len;
			ptr += sizeof (a);
		}
		if (v.iov_len > INT32_MAX - total)
			return -EINVAL;
		if (v.iov_len && (uintptr_t)v.iov_base > UINT32_MAX)
			return -EFAULT;
		total += v.iov_len;
		iov[i].base = (uintptr_t)v.iov_base;
		iov[i].len = v.iov_len;
	}
	int sent = 0;
	for (unsigned i = 0; i < count; i++) {
		if (!iov[i].len)
			continue;
		int n = tcp_call(s, access, SYS_write, iov[i].base, iov[i].len, 0, 0);
		if (n < 0)
			return sent ? sent : n;
		sent += n;
		if (n < iov[i].len)
			break;
	}
	return sent;
}

int
tcp_call(struct tcp_stream *s, int *access, int op, uint32_t buf, uint32_t len,
    uint32_t flags, uint32_t arg)
{
	int value;
	switch (op) {
	case SYS_bind:
	case SYS_connect:
		return address_call(s, op, buf, len);
	case SYS_listen:
		return local_tcp_listen(s, (int)buf);
	case SYS_shutdown:
		return s->id ? -ENOTSUP : local_tcp_shutdown(s->local, buf);
	case SYS_getpeername:
		return s->peer.sin_port ? tcp_result(&s->peer, sizeof (s->peer), buf, len) : -ENOTCONN;
	case SYS_getsockname: {
		if (s->local)
			return local_tcp_name(s->local, buf, len);
		/* The relay does not report its source endpoint. */
		struct sockaddr_in local = { .sin_family = AF_INET };
		return tcp_result(&local, sizeof (local), buf, len);
	}
	case SYS_getsockopt:
		if (buf != SOL_SOCKET)
			return -ENOPROTOOPT;
		if (len == SO_TYPE)
			value = SOCK_STREAM;
		else if (len == SO_REUSEADDR)
			value = s->reuse;
		else if (len == SO_ACCEPTCONN)
			value = local_tcp_listener(s->local);
		else if (len == SO_ERROR)
			value = s->id ? transport(ERROR_STATUS, s->id, NULL, 0) : 0;
		else
			return -ENOPROTOOPT;
		return tcp_result(&value, sizeof (value), flags, arg);
	case SYS_setsockopt:
		/* There is no TIME_WAIT state. Live binds remain exclusive. */
		if (buf != SOL_SOCKET || len != SO_REUSEADDR)
			return -ENOPROTOOPT;
		if (arg < sizeof (value))
			return -EINVAL;
		if (copyin((void *)(uintptr_t)flags, &value, sizeof (value)))
			return -EFAULT;
		s->reuse = value != 0;
		return 0;
	case SYS_ioctl:
		if (buf != FIONBIO)
			return -ENOTTY;
		if (copyin((void *)(uintptr_t)len, &value, sizeof (value)))
			return -EFAULT;
		*access = (*access & ~O_NONBLOCK) | (value ? O_NONBLOCK : 0);
		return 0;
	case SYS_writev:
		return tcp_writev(s, access, buf, len);
	case SYS_send:
	case SYS_write:
	case SYS_recv:
	case SYS_read:
		break;
	default:
		return -ENOTSUP;
	}
	if (!s->peer.sin_port)
		return -ENOTCONN;
	int send = op == SYS_send || op == SYS_write;
	if (flags & ~(MSG_DONTWAIT | MSG_XPG4_2 | (send ? MSG_NOSIGNAL : MSG_PEEK)))
		return -ENOTSUP;
	if (!len)
		return 0;
	void *ptr = (void *)(uintptr_t)buf;
	if (s->local)
		return local_tcp_io(s->local, send, ptr, len, flags & MSG_PEEK);
	int block = !(*access & (O_NONBLOCK | O_NDELAY)) && !(flags & MSG_DONTWAIT);
	if (send) {
		len = MIN(len, sizeof (data));
		if (copyin(ptr, data, len))
			return -EFAULT;
		int n = transport(SEND, s->id, data, len);
		return n == -EAGAIN && block ? TCP_WAIT : n;
	}

	/* An edge-triggered client can treat a short read as a drained
	 * socket. Do not expose the kernel bounce buffer as a short read. */
	unsigned done = 0;
	len = MIN(len, INT32_MAX);
	while (done < len) {
		unsigned chunk = MIN(len - done, sizeof (data));
		int n = transport(PEEK, s->id, data, chunk);
		if (n <= 0) {
			if (done)
				break;
			return n == -EAGAIN && block ? TCP_WAIT : n;
		}
		if (copyout(data, (char *)ptr + done, n))
			return done ? (int)done : -EFAULT;
		if (flags & MSG_PEEK)
			return n;
		if (transport(CONSUME, s->id, data, n) != n)
			return done ? (int)done : -EIO;
		done += n;
		if ((unsigned)n < chunk)
			break;
	}
	return done;
}
