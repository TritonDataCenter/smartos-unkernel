#pragma once
struct pipe_end;
struct pipe_end *pipe_pair(void);
struct pipe_end *pipe_peer(struct pipe_end *);
unsigned pipe_inode(struct pipe_end *);
int pipe_ready(struct pipe_end *);
void pipe_close(struct pipe_end *);
int pipe_io(struct pipe_end *, int, uint32_t, unsigned);
