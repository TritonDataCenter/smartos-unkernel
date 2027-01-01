#pragma once
#include <netinet/in.h>

/* Shared by duplicated and inherited descriptors until the last close. */
struct tcp_stream {
	struct sockaddr_in peer;
	struct local_tcp *local;
	unsigned id;
	int reuse;
};

#define TCP_WAIT (-4096) /* Worker retry, never exposed as a guest errno. */
int tcp_enabled(void);
int tcp_events(struct tcp_stream *);
void tcp_close(struct tcp_stream *);
int tcp_call(struct tcp_stream *, int *, int, uint32_t, uint32_t, uint32_t, uint32_t);

int tcp_result(const void *, unsigned, uint32_t, uint32_t);
int local_tcp_bind(struct tcp_stream *, const struct sockaddr_in *);
int local_tcp_listen(struct tcp_stream *, int);
int local_tcp_connect(struct tcp_stream *, uint16_t);
int local_tcp_accept(struct tcp_stream *, struct tcp_stream *, uint32_t, uint32_t);
void local_tcp_close(struct local_tcp *);
int local_tcp_events(struct local_tcp *);
int local_tcp_shutdown(struct local_tcp *, unsigned);
int local_tcp_io(struct local_tcp *, int, void *, unsigned, int);
int local_tcp_name(struct local_tcp *, uint32_t, uint32_t);
int local_tcp_listener(struct local_tcp *);
