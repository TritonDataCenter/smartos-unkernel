#pragma once
#include <netinet/in.h>

/* Shared by duplicated and inherited descriptors until the last close. */
struct tcp_stream {
	struct sockaddr_in peer;
	unsigned id;
};

#define TCP_WAIT (-4096) /* Worker retry, never exposed as a guest errno. */
int tcp_enabled(void);
int tcp_events(struct tcp_stream *);
void tcp_close(struct tcp_stream *);
int tcp_call(struct tcp_stream *, int *, int, uint32_t, uint32_t, uint32_t, uint32_t);
