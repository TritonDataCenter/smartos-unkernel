/* Guest-only IPv4 streams. A pending accept owns its endpoint even if
 * the client has already closed. No loopback data reaches the relay. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/socket.h>
#include <sys/errno.h>
#include <sys/poll.h>
#include "tcp.h"

#define LOCAL_IP __builtin_bswap32(0x7f000001U)
#define BACKLOG 8

static struct local_tcp {
	struct sockaddr_in name;
	uint16_t remote;
	unsigned backlog, pending, used;
	int accepted, rd_closed, wr_closed;
	struct local_tcp *queue[BACKLOG], *peer;
	unsigned char data[16384];
} pool[32];

static struct local_tcp *
find(uint16_t port)
{
	for (unsigned i = 0; i < ARRAY_SIZE(pool); i++)
		if (pool[i].name.sin_port == port && !pool[i].accepted)
			return &pool[i];
	return NULL;
}

static void
dequeue(struct local_tcp *listener, unsigned i)
{
	listener->pending--;
	for (; i < listener->pending; i++)
		listener->queue[i] = listener->queue[i + 1];
	listener->queue[i] = NULL;
}

/* One optional client, private to this worker and one request.
 * Connect through the same listener queue as guest applications. The client
 * owns its endpoint independently of guest descriptor tables. */
static struct tcp_stream preview;
static uint16_t preview_port;
static int too_large;
/* Only the one browser client needs a larger buffer. Ordinary guest TCP
 * endpoints keep their own bounded queues and normal backpressure. */
static unsigned char response[1024 * 1024];

__attribute__((export_name("previewStart")))
void
preview_start(unsigned port)
{
	/* A timed-out client may still be in a listener's backlog. Cancel
	 * only this request, leaving ordinary guest clients in FIFO order. */
	struct local_tcp *pending = preview.local ? preview.local->peer : NULL;
	struct local_tcp *listener = pending ? find(pending->name.sin_port) : NULL;
	for (unsigned i = 0; listener && i < listener->pending; i++) {
		if (listener->queue[i] == pending) {
			dequeue(listener, i);
			local_tcp_close(pending);
			break;
		}
	}
	if (preview.local)
		local_tcp_close(preview.local);
	bzero(&preview, sizeof (preview));
	preview_port = port <= 65535 ? __builtin_bswap16(port) : 0;
	too_large = 0;
}

__attribute__((export_name("previewSize")))
int
preview_size(void)
{
	if (too_large)
		return -EOVERFLOW;
	return preview.local ? (int)preview.local->used : -ECONNREFUSED;
}

__attribute__((export_name("previewBytes")))
uintptr_t
preview_bytes(void)
{
	return preview.local ? (uintptr_t)response : 0;
}

/* Direct requests stage an ASCII origin-form target followed by optional
 * UTF-8 JSON. Build all headers here and fit the complete request in one
 * guest socket buffer, including the longest path and largest body. */
#define MAX_TARGET 2048
#define MAX_JSON 8192
static unsigned char target[MAX_TARGET + MAX_JSON];

__attribute__((export_name("previewTarget")))
uintptr_t
preview_target(void)
{
	return (uintptr_t)target;
}

static int
request_page(uint16_t port, unsigned length, unsigned body)
{
	static const char suffix[] = " HTTP/1.0\r\nConnection: close\r\n";
	static const char json[] = "Content-Type: application/json\r\nContent-Length: ";
	_Static_assert(5 + sizeof (target) + sizeof (suffix) + sizeof (json) +
	    10 + 4 <= sizeof (pool[0].data), "preview exceeds guest buffer");
	if (length > MAX_TARGET || body > MAX_JSON || (length && target[0] != '/') ||
	    (length > 1 && target[1] == '/'))
		return -EINVAL;
	for (unsigned i = 0; i < length; i++)
		if (target[i] < '!' || target[i] > '~' || target[i] == '#' || target[i] == '\\')
			return -EINVAL;
	preview_port = 0;
	int err = local_tcp_connect(&preview, port);
	if (err || !preview.local || !preview.local->peer) {
		preview_start(0);
		return err ? err : -ECONNREFUSED;
	}
	struct local_tcp *server = preview.local->peer;
	unsigned char *p = server->data;
	bcopy(body ? "POST " : "GET ", p, body ? 5 : 4);
	p += body ? 5 : 4;
	if (length) {
		bcopy(target, p, length);
		p += length;
	} else {
		*p++ = '/';
	}
	bcopy(suffix, p, sizeof (suffix) - 1);
	p += sizeof (suffix) - 1;
	if (body) {
		bcopy(json, p, sizeof (json) - 1);
		p += sizeof (json) - 1;
		char digits[10];
		unsigned pos = sizeof (digits);
		for (unsigned n = body; n; n /= 10)
			digits[--pos] = '0' + n % 10;
		while (pos < sizeof (digits))
			*p++ = digits[pos++];
		bcopy("\r\n", p, 2);
		p += 2;
	}
	bcopy("\r\n", p, 2);
	p += 2;
	bcopy(target + length, p, body);
	server->used = p - server->data + body;
	preview.local->wr_closed = 1;
	return 0;
}

/* Unlike previewStart, this never arms a future listener. */
static int
direct_request(unsigned port, unsigned length, unsigned body)
{
	if (!port || port > 65535)
		return -EINVAL;
	if (preview_port || preview.local)
		return -EBUSY;
	return request_page(__builtin_bswap16(port), length, body);
}

__attribute__((export_name("previewGet")))
int
preview_get(unsigned port, unsigned length)
{
	return direct_request(port, length, 0);
}

__attribute__((export_name("previewPost")))
int
preview_post(unsigned port, unsigned length, unsigned body)
{
	if (!body || !length)
		return -EINVAL;
	return direct_request(port, length, body);
}

__attribute__((export_name("previewDone")))
int
preview_done(void)
{
	return preview.local && (too_large || !preview.local->peer ||
	    preview.local->peer->wr_closed);
}

static struct sockaddr_in
endpoint(uint16_t port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = port };
	a.sin_addr.s_addr = LOCAL_IP;
	return a;
}

int
local_tcp_bind(struct tcp_stream *s, const struct sockaddr_in *a)
{
	if (s->local || s->id)
		return -EINVAL;
	if (a->sin_addr.s_addr && a->sin_addr.s_addr != LOCAL_IP)
		return -EADDRNOTAVAIL;
	uint16_t port = a->sin_port;
	if (port && find(port))
		return -EADDRINUSE;
	/* The pool is much smaller than the ephemeral range. */
	for (unsigned p = 49152; !port; p++)
		if (!find(__builtin_bswap16(p)))
			port = __builtin_bswap16(p);
	struct local_tcp *l = find(0);
	if (!l)
		return -ENOBUFS;
	l->name = endpoint(port);
	l->name.sin_addr = a->sin_addr;
	s->local = l;
	return 0;
}

int
local_tcp_listen(struct tcp_stream *s, int backlog)
{
	if (s->id || (s->local && s->local->remote))
		return -EINVAL;
	if (!s->local) {
		int rc = local_tcp_bind(s, &(struct sockaddr_in){0});
		if (rc)
			return rc;
	}
	s->local->backlog = MIN(MAX(backlog, 1), BACKLOG);
	if (s->local->name.sin_port == preview_port)
		request_page(preview_port, 0, 0);
	return 0;
}

int
local_tcp_connect(struct tcp_stream *s, uint16_t port)
{
	struct local_tcp *listener = find(port);
	if (!listener || !listener->backlog || listener->pending >= listener->backlog)
		return -ECONNREFUSED;
	if (!s->local) {
		int rc = local_tcp_bind(s, &(struct sockaddr_in){0});
		if (rc)
			return rc;
	}
	struct local_tcp *server = find(0), *client = s->local;
	if (!server)
		return -ENOBUFS;
	server->accepted = 1;
	server->name = endpoint(port);
	server->remote = client->name.sin_port;
	server->peer = client;
	client->name.sin_addr.s_addr = LOCAL_IP;
	client->remote = port;
	client->peer = server;
	s->peer = server->name;
	listener->queue[listener->pending++] = server;
	return 0;
}

int
local_tcp_accept(struct tcp_stream *s, struct tcp_stream *out,
    uint32_t addr, uint32_t len)
{
	struct local_tcp *l = s->local;
	if (!l || !l->backlog)
		return -EINVAL;
	if (!l->pending)
		return -EAGAIN;
	struct local_tcp *server = l->queue[0];
	struct sockaddr_in peer = endpoint(server->remote);
	if (addr && tcp_result(&peer, sizeof (peer), addr, len))
		return -EFAULT;
	out->local = server;
	out->peer = peer;
	dequeue(l, 0);
	return 0;
}

void
local_tcp_close(struct local_tcp *l)
{
	while (l->pending)
		local_tcp_close(l->queue[--l->pending]);
	if (l->peer)
		l->peer->peer = NULL;
	bzero(l, sizeof (*l));
}

int
local_tcp_events(struct local_tcp *l)
{
	if (l->backlog)
		return l->pending ? POLLIN | POLLRDNORM : 0;
	if (!l->remote)
		return POLLHUP;
	int events = l->used || l->rd_closed || !l->peer || l->peer->wr_closed ?
	    POLLIN | POLLRDNORM : 0;
	if (!l->peer)
		return events | POLLHUP;
	if (l->rd_closed || l->peer->wr_closed)
		events |= POLLRDHUP;
	/* The preview is collected once and cannot drain mid-response.
	 * Wake writers even when full so the next write reports the limit. */
	if (!l->wr_closed && !l->peer->rd_closed &&
	    (l->peer == preview.local || l->peer->used < sizeof (l->data)))
		events |= POLLOUT;
	return events;
}

int
local_tcp_shutdown(struct local_tcp *l, unsigned how)
{
	if (!l || !l->remote)
		return -ENOTCONN;
	if (how > SHUT_RDWR)
		return -EINVAL;
	if (how != SHUT_WR) {
		l->rd_closed = 1;
		l->used = 0;
	}
	if (how != SHUT_RD)
		l->wr_closed = 1;
	return 0;
}

int
local_tcp_io(struct local_tcp *l, int send, void *ptr, unsigned len, int peek)
{
	struct local_tcp *peer = l->peer;
	if (send) {
		if (l->wr_closed || !peer || peer->rd_closed)
			return -EPIPE;
		int browser = peer == preview.local;
		unsigned capacity = browser ? sizeof (response) : sizeof (peer->data);
		if (browser && len > capacity - peer->used) {
			too_large = 1;
			peer->rd_closed = 1;
			return -EPIPE;
		}
		len = MIN(len, capacity - peer->used);
		if (!len)
			return -EAGAIN;
		if (copyin(ptr, (browser ? response : peer->data) + peer->used, len))
			return -EFAULT;
		peer->used += len;
	} else {
		if (!l->used)
			return l->rd_closed || !peer || peer->wr_closed ? 0 : -EAGAIN;
		len = MIN(len, l->used);
		if (copyout(l->data, ptr, len))
			return -EFAULT;
		if (!peek) {
			l->used -= len;
			for (unsigned i = 0; i < l->used; i++)
				l->data[i] = l->data[i + len];
		}
	}
	return len;
}

int
local_tcp_name(struct local_tcp *l, uint32_t buf, uint32_t len)
{
	return tcp_result(&l->name, sizeof (l->name), buf, len);
}

int local_tcp_listener(struct local_tcp *l) { return l && l->backlog; }
