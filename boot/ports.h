#pragma once

struct event_queue;
struct event_queue *fd_port(unsigned);
int new_port_fd(struct event_queue *, unsigned);
void close_port(struct event_queue *);
