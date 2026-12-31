/* A bounded datagram mailbox per socket. No host network imports. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/errno.h>
#include <netinet/in.h>
#include "loopback.h"
#include "tcp.h"
extern int dns_reply(struct local_udp *, uint32_t, unsigned, uint16_t);

#define SOCKETS 32
static struct local_udp pool[SOCKETS];

struct local_udp *
udp_open(unsigned af, int raw)
{
	for (unsigned i = 0; i < SOCKETS; i++)
		if (!pool[i].af) {
			pool[i].af = af;
			pool[i].raw = raw;
			return &pool[i];
		}
	return NULL;
}

int udp_ready(struct local_udp *s) { return s->raw ? s->size != 0 : s->source != 0; }

void udp_close(struct local_udp *s) { bzero(s, sizeof (*s)); }

static struct local_udp *
find(unsigned af, uint16_t port)
{
	for (unsigned i = 0; i < SOCKETS; i++)
		if (!pool[i].raw && pool[i].af == af && pool[i].port == port)
			return &pool[i];
	return NULL;
}

static void
autobind(struct local_udp *s)
{
	for (unsigned p = 49152; !s->port; p++) {
		uint16_t port = __builtin_bswap16(p);
		if (!find(s->af, port))
			s->port = port;
	}
}

union endpoint {
	struct sockaddr_in v4;
	struct sockaddr_in6 v6;
};

int
loopback_destination(unsigned af, uint32_t ptr, unsigned len, int bind, uint16_t *port)
{
	union endpoint a;
	unsigned size = af == AF_INET ? sizeof (a.v4) : sizeof (a.v6);
	if (len < size)
		return -EINVAL;
	if (copyin((void *)(uintptr_t)ptr, &a, size))
		return -EFAULT;
	if (a.v4.sin_family != af)
		return -EAFNOSUPPORT;
	if (af == AF_INET) {
		uint32_t ip = a.v4.sin_addr.s_addr;
		if (ip != __builtin_bswap32(0x7f000001) && (!bind || ip))
			return bind ? -EADDRNOTAVAIL : -ENETUNREACH;
	} else {
		if (a.v6.sin6_scope_id > 1)
			return bind ? -EADDRNOTAVAIL : -ENETUNREACH;
		const uint8_t *ip = a.v6.sin6_addr.s6_addr;
		for (int i = 0; i < 16; i++)
			if (ip[i] != (i == 15) && !(bind && i == 15 && !ip[i]))
				return bind ? -EADDRNOTAVAIL : -ENETUNREACH;
	}
	if (!port) /* ICMP has no transport port. */
		return 0;
	*port = a.v4.sin_port;
	return bind || *port ? 0 : -EINVAL;
}

int
loopback_source(unsigned af, uint16_t port, uint32_t ptr, uint32_t *length)
{
	unsigned cap = *length;
	union endpoint a = {0};
	unsigned size = af == AF_INET ? sizeof (a.v4) : sizeof (a.v6);
	a.v4.sin_family = af;
	a.v4.sin_port = port;
	if (af == AF_INET)
		a.v4.sin_addr.s_addr = __builtin_bswap32(0x7f000001);
	else
		a.v6.sin6_addr.s6_addr[15] = 1;
	*length = size;
	return -copyout(&a, (void *)(uintptr_t)ptr, cap < size ? cap : size);
}

static int
write_address(unsigned af, uint16_t port, uint32_t ptr, uint32_t length)
{
	unsigned cap;
	if (copyin((void *)(uintptr_t)length, &cap, sizeof (cap)) ||
	    loopback_source(af, port, ptr, &cap))
		return -EFAULT;
	return -copyout(&cap, (void *)(uintptr_t)length, sizeof (cap));
}

int
udp_call(struct local_udp *s, int op, uint32_t buf, uint32_t len, uint32_t flags,
    uint32_t addr, uint32_t addrlen)
{
	uint16_t port;
	int err;
	if (s->raw && op != SYS_ioctl)
		return icmp_call(s, op, buf, len, flags, addr, addrlen);
	switch (op) {
	case SYS_ioctl:
		return udp_ioctl(s->af, buf, len);
	case SYS_bind:
	case SYS_connect:
		err = loopback_destination(s->af, buf, len, op == SYS_bind, &port);
		if (err)
			return err;
		if (op == SYS_bind) {
			if (s->port)
				return -EINVAL;
			if (port && find(s->af, port))
				return -EADDRINUSE;
			s->port = port;
		} else {
			s->peer = port;
		}
		autobind(s);
		return 0;
	case SYS_getpeername:
		return s->peer ? write_address(s->af, s->peer, buf, len) : -ENOTCONN;
	case SYS_getsockname:
		return write_address(s->af, s->port, buf, len);
	case SYS_write:
	case SYS_send:
	case SYS_sendto: {
		if (flags & ~MSG_DONTWAIT)
			return -ENOTSUP;
		if (len > sizeof (s->data))
			return -EMSGSIZE;
		port = s->peer;
		if (op == SYS_sendto && addr) {
			err = loopback_destination(s->af, addr, addrlen, 0, &port);
			if (err)
				return err;
		}
		if (!port)
			return -EDESTADDRREQ;
		autobind(s);
		struct local_udp *to = find(s->af, port);
		if (!to && port == __builtin_bswap16(53) && tcp_enabled())
			return dns_reply(s, buf, len, port);
		if (!to || (to->peer && to->peer != s->port))
			return -ECONNREFUSED;
		if (to->source)
			return -EAGAIN;
		if (copyin((void *)(uintptr_t)buf, to->data, len))
			return -EFAULT;
		to->size = len;
		to->source = s->port;
		return len;
	}
	case SYS_read:
	case SYS_recv:
	case SYS_recvfrom:
		if (flags & ~(MSG_PEEK | MSG_DONTWAIT))
			return -ENOTSUP;
		if (!s->source)
			return -EAGAIN;
		if (op == SYS_recvfrom && addr) {
			err = write_address(s->af, s->source, addr, addrlen);
			if (err)
				return err;
		}
		if (len > s->size)
			len = s->size;
		if (copyout(s->data, (void *)(uintptr_t)buf, len))
			return -EFAULT;
		if (!(flags & MSG_PEEK))
			s->source = 0;
		return len;
	default:
		return -ENOTSUP;
	}
}
