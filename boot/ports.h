#pragma once

struct event_queue;
struct pipe_end *fd_pipe(unsigned);
void forget_pipe_fd(unsigned);
struct event_queue *fd_port(unsigned);
int new_port_fd(struct event_queue *, unsigned);
void close_port(struct event_queue *);
int port_ready(struct event_queue *);
int receive_port(struct event_queue *, uint32_t);
void wake_port(struct event_queue *, int);
