/* Outbound IPv4 streams. The worker owns transport queues. Only kernel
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
	if (!s->id)
		return POLLHUP;
	int ev = transport(EVENTS, s->id, NULL, 0);
	return (ev & POLLIN) ? ev | POLLRDNORM : ev;
}

void
tcp_close(struct tcp_stream *s)
{
	if (s->id)
		(void) transport(CLOSE, s->id, NULL, 0);
}

static int
connect_stream(struct tcp_stream *s, uint32_t ptr, unsigned len)
{
	struct sockaddr_in a;
	if (s->id)
		return -EISCONN;
	if (len < sizeof (a))
		return -EINVAL;
	if (copyin((void *)(uintptr_t)ptr, &a, sizeof (a)))
		return -EFAULT;
	if (a.sin_family != AF_INET)
		return -EAFNOSUPPORT;
	uint32_t ip = __builtin_bswap32(a.sin_addr.s_addr);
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

static int
copy_result(const void *src, unsigned size, uint32_t ptr, uint32_t lenptr)
{
	unsigned cap;
	void *length = (void *)(uintptr_t)lenptr;
	if (copyin(length, &cap, sizeof (cap)) ||
	    copyout(src, (void *)(uintptr_t)ptr, MIN(size, cap)) ||
	    copyout(&size, length, sizeof (size)))
		return -EFAULT;
	return 0;
}

int
tcp_call(struct tcp_stream *s, int *access, int op, uint32_t buf, uint32_t len,
    uint32_t flags, uint32_t arg)
{
	int value;
	switch (op) {
	case SYS_connect:
		return connect_stream(s, buf, len);
	case SYS_getpeername:
		return s->id ? copy_result(&s->peer, sizeof (s->peer), buf, len) : -ENOTCONN;
	case SYS_getsockname: {
		/* The relay does not report its source endpoint. */
		struct sockaddr_in local = { .sin_family = AF_INET };
		return copy_result(&local, sizeof (local), buf, len);
	}
	case SYS_getsockopt:
		if (buf != SOL_SOCKET)
			return -ENOPROTOOPT;
		if (len == SO_TYPE)
			value = SOCK_STREAM;
		else if (len == SO_ERROR)
			value = s->id ? transport(ERROR_STATUS, s->id, NULL, 0) : 0;
		else
			return -ENOPROTOOPT;
		return copy_result(&value, sizeof (value), flags, arg);
	case SYS_setsockopt:
		return -ENOPROTOOPT;
	case SYS_ioctl:
		if (buf != FIONBIO)
			return -ENOTTY;
		if (copyin((void *)(uintptr_t)len, &value, sizeof (value)))
			return -EFAULT;
		*access = (*access & ~O_NONBLOCK) | (value ? O_NONBLOCK : 0);
		return 0;
	case SYS_send:
	case SYS_write:
	case SYS_recv:
	case SYS_read:
		break;
	default:
		return -ENOTSUP;
	}
	if (!s->id)
		return -ENOTCONN;
	int send = op == SYS_send || op == SYS_write;
	if (flags & ~(MSG_DONTWAIT | MSG_XPG4_2 | (send ? MSG_NOSIGNAL : MSG_PEEK)))
		return -ENOTSUP;
	if (!len)
		return 0;
	void *ptr = (void *)(uintptr_t)buf;
	len = MIN(len, sizeof (data));
	if (send && copyin(ptr, data, len))
		return -EFAULT;
	int n = transport(send ? SEND : PEEK, s->id, data, len);
	if (n == -EAGAIN && !(*access & (O_NONBLOCK | O_NDELAY)) && !(flags & MSG_DONTWAIT))
		return TCP_WAIT;
	if (!send && n > 0) {
		if (copyout(data, ptr, n))
			return -EFAULT;
		if (!(flags & MSG_PEEK))
			return transport(CONSUME, s->id, data, n);
	}
	return n;
}
