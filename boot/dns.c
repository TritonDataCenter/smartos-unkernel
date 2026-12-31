/* Wisp proxy DNS. Keep issued addresses stable until the worker exits.
 * The relay resolves the hostname when TCP connects, never at lookup. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include "loopback.h"

#define FIRST_IP 0xc6120001U /* 198.18.0.1 */
#define MAX_NAMES 256
static char names[MAX_NAMES][254];
static unsigned used;

const char *
dns_name(uint32_t ip)
{
	unsigned i = __builtin_bswap32(ip) - FIRST_IP;
	return i < used ? names[i] : NULL;
}

static uint32_t
allocate_name(const char *name)
{
	for (unsigned i = 0; i < used; i++)
		if (!strcmp(names[i], name))
			return __builtin_bswap32(FIRST_IP + i);
	if (used == MAX_NAMES)
		return 0;
	(void) strlcpy(names[used], name, sizeof (names[0]));
	return __builtin_bswap32(FIRST_IP + used++);
}

/* libresolv_joy sends one uncompressed IN question to 127.0.0.1:53.
 * Accept hostname labels only. Return NODATA for AAAA and other types. */
int
dns_reply(struct local_udp *s, uint32_t addr, unsigned len, uint16_t port)
{
	if (s->source)
		return -EAGAIN;
	if (len < 17 || len > 12 + 255 + 4)
		return -EINVAL;
	uint8_t *data = (uint8_t *)s->data;
	if (copyin((void *)(uintptr_t)addr, data, len))
		return -EFAULT;
	if ((data[2] & ~1) || data[3] || data[4] || data[5] != 1 ||
	    data[6] || data[7] || data[8] || data[9] || data[10] || data[11])
		return -EINVAL;
	char name[254];
	unsigned n = 0, i = 12;
	while (i < len && data[i]) {
		unsigned l = data[i++];
		if (l > 63 || i + l > len || n + !!n + l >= sizeof (name) ||
		    data[i] == '-' || data[i + l - 1] == '-')
			return -EINVAL;
		if (n)
			name[n++] = '.';
		for (unsigned j = 0; j < l; j++) {
			uint8_t c = data[i++];
			if (c >= 'A' && c <= 'Z')
				c += 'a' - 'A';
			if ((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '-')
				return -EINVAL;
			name[n++] = c;
		}
	}
	name[n] = 0;
	if (!n || i + 5 != len || data[i + 3] || data[i + 4] != 1)
		return -EINVAL;
	data[2] |= 0x80;
	data[3] = 0x80;
	s->size = len;
	if (!data[i + 1] && data[i + 2] == 1) {
		uint32_t ip = allocate_name(name);
		if (ip) {
			/* Compressed name, A, IN, TTL 60, RDLENGTH 4. */
			const uint8_t answer[] = { 0xc0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4 };
			data[7] = 1;
			bcopy(answer, data + len, sizeof (answer));
			bcopy(&ip, data + len + sizeof (answer), sizeof (ip));
			s->size += sizeof (answer) + sizeof (ip);
		} else {
			data[3] |= 2; /* SERVFAIL. Never recycle another name's IP. */
		}
	}
	s->source = port;
	return len;
}
