#pragma once
struct local_udp {
	unsigned af, raw;
	uint16_t port, peer, source;
	unsigned size;
	int timestamp;
	int64_t received_ms;
	char data[8192];
};
int loopback_destination(unsigned, uint32_t, unsigned, int, uint16_t *);
int loopback_source(unsigned, uint16_t, uint32_t, uint32_t *);
int icmp_call(struct local_udp *, int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
struct local_udp *udp_open(unsigned, int);
int udp_ready(struct local_udp *);
void udp_close(struct local_udp *);
int udp_ioctl(unsigned, unsigned, uint32_t);
int udp_call(struct local_udp *, int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
