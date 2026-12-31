#pragma once
struct local_udp;
struct local_udp *udp_open(unsigned);
void udp_close(struct local_udp *);
int udp_ioctl(unsigned, unsigned, uint32_t);
int udp_call(struct local_udp *, int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
