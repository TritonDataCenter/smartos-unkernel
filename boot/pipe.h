#pragma once
struct pipe_end;
int fifo_open(void *, int, struct pipe_end **);
void fifo_close(struct pipe_end *, int);
struct pipe_end *pipe_pair(int stream);
struct pipe_end *pipe_peer(struct pipe_end *);
unsigned pipe_inode(struct pipe_end *);
uint64_t pipe_generation(struct pipe_end *, unsigned);
int pipe_ready(struct pipe_end *);
int pipe_buffer(struct pipe_end *, int, unsigned);
void pipe_close(struct pipe_end *);
void cancel_pipe_wait(unsigned);
int pipe_copy(struct pipe_end *, void *, unsigned);
int pipe_io(struct pipe_end *, int, uint32_t, unsigned);
