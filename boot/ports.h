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
void forget_port_files(struct event_queue *);
void port_file_changed(const char *, unsigned);
int port_file_call(struct event_queue *, unsigned, uint32_t, unsigned, uint32_t);
uint64_t port_file_sequence(void);
unsigned pending_port_files(struct event_queue *);
int receive_port_file(struct event_queue *, uint32_t);
