/* eventfd belongs to an open file description, including across dup/fork. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include "counter.h"

#define COUNTER_DEVICE 6

int
is_counter(const struct stat64_32 *st)
{
	return S_ISCHR(st->st_mode) && st->st_dev == 3 && st->st_rdev == COUNTER_DEVICE;
}

int
counter_stat(const char *path, struct stat64_32 *st)
{
	if (strcmp(path, "/dev/eventfd"))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = COUNTER_DEVICE;
	st->st_mode = S_IFCHR | 0666;
	st->st_nlink = 1;
	return 1;
}

int
counter_call(struct counter *c, int op, uint32_t arg, uint32_t size)
{
	if (op == SYS_ioctl) {
		if (arg != EVENTFDIOC_SEMAPHORE)
			return -ENOTTY;
		c->semaphore ^= 1;
		return 0;
	}
	uint64_t n;
	if (size < sizeof (n))
		return -EINVAL;
	if (op == SYS_read) {
		if (!c->value)
			return -EAGAIN;
		n = c->semaphore ? 1 : c->value;
		if (copyout(&n, (void *)(uintptr_t)arg, sizeof (n)))
			return -EFAULT;
		c->value -= n;
	} else {
		if (copyin((void *)(uintptr_t)arg, &n, sizeof (n)))
			return -EFAULT;
		if (n == UINT64_MAX)
			return -EINVAL;
		if (n > UINT64_MAX - 1 - c->value)
			return -EAGAIN;
		if (!c->value && n)
			c->generation++;
		c->value += n;
	}
	return sizeof (n);
}
