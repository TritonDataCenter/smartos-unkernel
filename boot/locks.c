/* Whole-file POSIX locks for SQLite and service daemons. These belong to a
 * process, even if a fork child shares the same file description. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/stat.h>
#include <sys/fcntl.h>
#include <sys/errno.h>

static struct lock {
	dev_t dev;
	ino_t ino;
	pid_t pid;
	short type;
} locks[64];

static int
same_file(struct lock *l, const struct stat64_32 *st)
{
	return l->pid && l->dev == st->st_dev && l->ino == st->st_ino;
}

void
unlock_file(const struct stat64_32 *st)
{
	for (struct lock *l = locks; l < locks + 64; l++)
		if (same_file(l, st) && l->pid == curproc->p_pid)
			l->pid = 0;
}

static int
whole_lock(const struct stat64_32 *st, int access, int query, short *type, pid_t *pid)
{
	if (!S_ISREG(st->st_mode))
		return -ENOTSUP;
	access &= O_ACCMODE;
	if (*type == F_UNLCK && !query) {
		unlock_file(st);
		return 0;
	}
	if (*type != F_RDLCK && *type != F_WRLCK)
		return -EINVAL;
	if (!query && ((*type == F_WRLCK && access == O_RDONLY) ||
	    (*type == F_RDLCK && access == O_WRONLY)))
		return -EBADF;
	struct lock *slot = NULL;
	for (struct lock *l = locks; l < locks + 64; l++) {
		if (!slot && !l->pid)
			slot = l;
		if (!same_file(l, st))
			continue;
		if (l->pid == curproc->p_pid) {
			slot = l;
			continue;
		}
		if (*type == F_RDLCK && l->type == F_RDLCK)
			continue;
		if (!query)
			return -EAGAIN;
		*type = l->type;
		*pid = l->pid;
		return 0;
	}
	if (query) {
		*type = F_UNLCK;
		return 0;
	}
	if (!slot)
		return -ENOLCK;
	*slot = (struct lock){ st->st_dev, st->st_ino, curproc->p_pid, *type };
	return 0;
}

/* Decode the calling process's flock ABI before testing for a whole-file
 * request. An i386 small-file PID overlaps the legacy large-file length,
 * and native amd64 inserts padding before the 64-bit start offset. */
int
lock_file(const struct stat64_32 *st, int access, int cmd, uint32_t addr)
{
	union {
		flock32_t small;
		flock64_32_t large;
		flock64_64_t native;
	} req;
	int large = cmd == F_GETLK64 || cmd == F_SETLK64 || cmd == F_SETLKW64;
	int native = curproc->p_model == DATAMODEL_LP64;
	if (native && large)
		return -EINVAL;
	size_t n = native ? sizeof (req.native) :
	    large ? sizeof (req.large) : sizeof (req.small);
	void *arg = (void *)(uintptr_t)addr;
	if (copyin(arg, &req, n))
		return -EFAULT;
	if (req.small.l_whence || (native ? req.native.l_start || req.native.l_len :
	    large ? req.large.l_start || req.large.l_len : req.small.l_start || req.small.l_len))
		return -ENOTSUP;
	int query = cmd == F_GETLK || cmd == F_GETLK64;
	pid_t pid = 0;
	int rc = whole_lock(st, access, query, &req.small.l_type, &pid);
	if (rc || !query)
		return rc;
	if (pid) {
		if (native) {
			req.native.l_pid = pid;
			req.native.l_sysid = 0;
		} else if (large) {
			req.large.l_pid = pid;
			req.large.l_sysid = 0;
		} else {
			req.small.l_pid = pid;
			req.small.l_sysid = 0;
		}
	}
	return -copyout(&req, arg, n);
}
