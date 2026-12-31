/* Early SQLite uses 64-bit, whole-file POSIX locks. These belong to a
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

int
lock_file(const struct stat64_32 *st, int access, int cmd, uint32_t addr)
{
	flock64_32_t req;
	void *arg = (void *)(uintptr_t)addr;
	if (copyin(arg, &req, sizeof (req)))
		return -EFAULT;
	if (!S_ISREG(st->st_mode) || req.l_start || req.l_len || req.l_whence)
		return -ENOTSUP;
	if (req.l_type == F_UNLCK && cmd != F_GETLK64) {
		unlock_file(st);
		return 0;
	}
	if (req.l_type != F_RDLCK && req.l_type != F_WRLCK)
		return -EINVAL;
	if (cmd != F_GETLK64 && ((req.l_type == F_WRLCK && access == O_RDONLY) ||
	    (req.l_type == F_RDLCK && access == O_WRONLY)))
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
		if (req.l_type == F_RDLCK && l->type == F_RDLCK)
			continue;
		if (cmd != F_GETLK64)
			return -EAGAIN;
		req.l_type = l->type;
		req.l_pid = l->pid;
		req.l_sysid = 0;
		return -copyout(&req, arg, sizeof (req));
	}
	if (cmd == F_GETLK64) {
		req.l_type = F_UNLCK;
		return -copyout(&req, arg, sizeof (req));
	}
	if (!slot)
		return -ENOLCK;
	*slot = (struct lock){ st->st_dev, st->st_ino, curproc->p_pid, req.l_type };
	return 0;
}
