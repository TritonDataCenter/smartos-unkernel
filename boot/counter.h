#pragma once
struct counter {
	uint64_t value, generation;
	int semaphore;
};
int counter_stat(const char *, struct stat64_32 *);
int is_counter(const struct stat64_32 *);
int counter_call(struct counter *, int, uint32_t, uint32_t);
