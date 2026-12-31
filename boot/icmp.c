/* Private dual-stack loopback. The only raw datagrams accepted are echo requests. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/errno.h>
#include <sys/uio.h>
#include <sys/sysmacros.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <netinet/ip6.h>
#include <netinet/icmp6.h>
#include "loopback.h"

__attribute__((import_module("host"), import_name("wallMillis")))
extern int64_t wall_millis(void);

static uint16_t
checksum(const uint8_t *p, unsigned n, unsigned sum)
{
	for (; n >= 2; n -= 2, p += 2)
		sum += p[0] * 256 + p[1];
	if (n)
		sum += p[0] * 256;
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	return ~sum;
}

static int
echo(struct local_udp *s, uint32_t buf, unsigned len, unsigned flags,
    uint32_t addr, unsigned addrlen)
{
	if (flags & ~(MSG_XPG4_2 | MSG_DONTWAIT))
		return -ENOTSUP;
	if (len < ICMP_MINLEN)
		return -EINVAL;
	int rc = loopback_destination(s->af, addr, addrlen, 0, NULL);
	if (rc)
		return rc;
	int v6 = s->af == AF_INET6;
	unsigned header = v6 ? 0 : sizeof (struct ip);
	if (len > sizeof (s->data) - (v6 ? sizeof (ip6_t) : sizeof (struct ip)))
		return -EMSGSIZE;
	if (s->size)
		return -EAGAIN;
	uint8_t *msg = (uint8_t *)s->data + header;
	if (copyin((void *)(uintptr_t)buf, msg, len))
		return -EFAULT;
	if (msg[0] != (v6 ? ICMP6_ECHO_REQUEST : ICMP_ECHO) || msg[1])
		return -ENOTSUP;
	if (!v6 && checksum(msg, len, 0)) /* Invalid checksums are silently discarded. */
		return len;
	msg[0] = v6 ? ICMP6_ECHO_REPLY : ICMP_ECHOREPLY;
	msg[2] = msg[3] = 0;
	/* The IPv6 raw socket supplies its checksum. Both addresses in the
	 * pseudo-header are ::1, and lengths are bounded by the lo0 MTU. */
	uint16_t sum = checksum(msg, len, v6 ? 2 + len + IPPROTO_ICMPV6 : 0);
	msg[2] = sum >> 8;
	msg[3] = sum;
	if (!v6) {
		struct ip ip = {
			.ip_v = IPVERSION, .ip_hl = sizeof (ip) / 4,
			.ip_len = __builtin_bswap16(sizeof (ip) + len),
			.ip_ttl = 64, .ip_p = IPPROTO_ICMP,
			.ip_src.s_addr = __builtin_bswap32(INADDR_LOOPBACK),
			.ip_dst.s_addr = __builtin_bswap32(INADDR_LOOPBACK)
		};
		ip.ip_sum = __builtin_bswap16(checksum((uint8_t *)&ip, sizeof (ip), 0));
		bcopy(&ip, s->data, sizeof (ip));
	}
	s->size = len + header;
	s->received_ms = wall_millis();
	return len;
}

static int
message(struct local_udp *s, int op, uint32_t ptr, unsigned flags)
{
	if (!(flags & MSG_XPG4_2) || (flags & ~(MSG_XPG4_2 | MSG_PEEK | MSG_DONTWAIT)))
		return -ENOTSUP;
	struct msghdr32 msg;
	struct iovec32 v;
	if (copyin((void *)(uintptr_t)ptr, &msg, sizeof (msg)))
		return -EFAULT;
	if (msg.msg_iovlen != 1)
		return -ENOTSUP;
	if (copyin((void *)(uintptr_t)msg.msg_iov, &v, sizeof (v)))
		return -EFAULT;
	if (op == SYS_sendmsg) {
		if (msg.msg_controllen)
			return -ENOTSUP;
		return echo(s, v.iov_base, v.iov_len, flags, msg.msg_name, msg.msg_namelen);
	}
	if (!s->size)
		return -EAGAIN;
	unsigned n = MIN(v.iov_len, s->size);
	msg.msg_flags = n < s->size ? MSG_TRUNC : 0;
	if (copyout(s->data, (void *)(uintptr_t)v.iov_base, n))
		return -EFAULT;
	if (msg.msg_name) {
		if (loopback_source(s->af, 0, msg.msg_name, &msg.msg_namelen))
			return -EFAULT;
	} else {
		msg.msg_namelen = 0;
	}
	unsigned space = msg.msg_controllen;
	msg.msg_controllen = 0;
	if (s->timestamp) {
		struct {
			struct cmsghdr hdr;
			int32_t sec, usec;
		} stamp = { { sizeof (stamp), SOL_SOCKET, SO_TIMESTAMP },
		    s->received_ms / 1000, s->received_ms % 1000 * 1000 };
		if (space < sizeof (stamp))
			msg.msg_flags |= MSG_CTRUNC;
		else if (copyout(&stamp, (void *)(uintptr_t)msg.msg_control, sizeof (stamp)))
			return -EFAULT;
		else
			msg.msg_controllen = sizeof (stamp);
	}
	if (copyout(&msg, (void *)(uintptr_t)ptr, sizeof (msg)))
		return -EFAULT;
	if (!(flags & MSG_PEEK))
		s->size = 0;
	return n;
}

int
icmp_call(struct local_udp *s, int op, uint32_t a, uint32_t b, uint32_t c,
    uint32_t d, uint32_t e)
{
	switch (op) {
	case SYS_sendto:
		return echo(s, a, b, c, d, e);
	case SYS_sendmsg:
	case SYS_recvmsg:
		return message(s, op, a, b);
	case SYS_setsockopt: {
		int value;
		if (d != sizeof (value))
			return -EINVAL;
		if (copyin((void *)(uintptr_t)c, &value, sizeof (value)))
			return -EFAULT;
		if (a == SOL_SOCKET && b == SO_TIMESTAMP) {
			s->timestamp = value != 0;
			return 0;
		}
		/* Buffer hints are capped at one MTU. We never fragment. */
		if (a == SOL_SOCKET && (b == SO_RCVBUF || b == SO_SNDBUF))
			return value > 0 ? 0 : -EINVAL;
		if ((s->af == AF_INET && a == IPPROTO_IP && b == IP_DONTFRAG) ||
		    (s->af == AF_INET6 && a == IPPROTO_IPV6 && b == IPV6_DONTFRAG))
			return 0;
		return -ENOPROTOOPT;
	}
	default:
		return -ENOTSUP;
	}
}
