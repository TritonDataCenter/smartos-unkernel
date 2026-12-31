/* Read-only interface configuration for the guest's loopback and optional Wisp link. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/syscall.h>
#include <sys/errno.h>
#include <netinet/in.h>
#include <net/if.h>
#include <net/if_types.h>
#include "loopback.h"
#include "tcp.h"

static void
address(struct lifreq *r, unsigned af, int mask)
{
	if (!strncmp(r->lifr_name, "wisp0", 6)) {
		struct sockaddr_in *a = (void *)&r->lifr_addr;
		r->lifr_type = IFT_OTHER;
		r->lifr_addrlen = 32;
		a->sin_family = AF_INET;
		a->sin_addr.s_addr = mask ? 0xffffffff : __builtin_bswap32(0xc0000201);
		return;
	}
	r->lifr_type = IFT_LOOP;
	r->lifr_addrlen = af == AF_INET ? 8 : 128;
	if (af == AF_INET) {
		struct sockaddr_in *a = (void *)&r->lifr_addr;
		a->sin_family = af;
		a->sin_addr.s_addr = __builtin_bswap32(mask ? 0xff000000 : 0x7f000001);
	} else {
		struct sockaddr_in6 *a = (void *)&r->lifr_addr;
		a->sin6_family = af;
		if (mask)
			__builtin_memset(&a->sin6_addr, 255, 16);
		else
			a->sin6_addr.s6_addr[15] = 1;
	}
}

static int
list(unsigned af, int flags, uint32_t dst, int len)
{
	if (af && af != AF_INET && af != AF_INET6)
		return -EAFNOSUPPORT;
	struct lifreq records[3] = {0};
	unsigned n = 0;
	for (unsigned family = AF_INET; ; family = AF_INET6) {
		if (!(flags & LIFC_EXTERNAL_SOURCE) && (!af || af == family)) {
			bcopy("lo0", records[n].lifr_name, 4);
			address(&records[n++], family, 0);
		}
		if (family == AF_INET6)
			break;
	}
	/* libresolv_joy checks LIFC_EXTERNAL_SOURCE before sending DNS. */
	if (tcp_enabled() && (!af || af == AF_INET)) {
		bcopy("wisp0", records[n].lifr_name, 6);
		address(&records[n++], AF_INET, 0);
	}
	if (len < 0)
		return n;
	if (n > len / sizeof (*records))
		n = len / sizeof (*records);
	int bytes = n * sizeof (*records);
	return bytes && copyout(records, (void *)(uintptr_t)dst, bytes) ? -EFAULT : bytes;
}

int
udp_ioctl(unsigned af, unsigned cmd, uint32_t ptr)
{
	void *buf = (void *)(uintptr_t)ptr;
	if (cmd == SIOCGLIFNUM) {
		struct lifnum q;
		if (copyin(buf, &q, sizeof (q)))
			return -EFAULT;
		q.lifn_count = list(q.lifn_family, q.lifn_flags, 0, -1);
		return q.lifn_count < 0 ? q.lifn_count : -copyout(&q, buf, sizeof (q));
	}
	if (cmd == SIOCGLIFCONF || cmd == O_SIOCGLIFCONF) {
		struct lifconf32 q;
		if (copyin(buf, &q, sizeof (q)))
			return -EFAULT;
		if (q.lifc_len < 0)
			return -EINVAL;
		q.lifc_len = list(q.lifc_family, q.lifc_flags, q.lifc_buf, q.lifc_len);
		return q.lifc_len < 0 ? q.lifc_len : -copyout(&q, buf, sizeof (q));
	}
	struct lifreq r = {0};
	if (copyin(buf, r.lifr_name, sizeof (r.lifr_name)))
		return -EFAULT;
	int wisp = tcp_enabled() && af == AF_INET && !strncmp(r.lifr_name, "wisp0", 6);
	if (!wisp && strncmp(r.lifr_name, "lo0", 4))
		return -ENXIO;
	r.lifr_type = wisp ? IFT_OTHER : IFT_LOOP;
	switch (cmd) {
	case SIOCGLIFADDR:
	case SIOCGLIFSUBNET:
	case SIOCGLIFNETMASK:
		address(&r, af, cmd == SIOCGLIFNETMASK);
		if (!wisp && cmd == SIOCGLIFSUBNET && af == AF_INET)
			((struct sockaddr_in *)&r.lifr_addr)->sin_addr.s_addr = 127;
		break;
	case SIOCGLIFFLAGS:
		r.lifr_flags = IFF_UP | (wisp ? 0 : IFF_LOOPBACK) | IFF_RUNNING |
		    (af == AF_INET ? IFF_IPV4 : IFF_IPV6);
		break;
	case SIOCGLIFDADSTATE: r.lifr_dadstate = DAD_DONE; break;
	case SIOCGLIFINDEX: r.lifr_index = wisp ? 2 : 1; break;
	case SIOCGLIFMTU: r.lifr_mtu = wisp ? 1500 : 8192; break;
	case SIOCGLIFZONE:
	case SIOCGLIFGROUPNAME:
	case SIOCGLIFMETRIC: break;
	default: return -ENOTSUP;
	}
	return -copyout(&r, buf, sizeof (r));
}
