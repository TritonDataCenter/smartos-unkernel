/* Local door descriptors and namefs attachments for bootstrap servers. */
#include <sys/param.h>
#include <sys/cred_impl.h>
#include <sys/systm.h>
#include <sys/door.h>
#include <sys/fcntl.h>
#include <sys/errno.h>
#include <sys/mount.h>
#include <sys/modctl.h>
#include "doors.h"
#include "evchannel.h"
#include "datalink.h"
#include "ramfile.h"

#define DOOR_COUNT 256
static struct boot_door doors[DOOR_COUNT];
static unsigned serial;

void
boot_door_close(struct boot_door *d)
{
	if (--d->refs == 0)
		bzero(d, sizeof (*d));
}

void
boot_doors_exit(void)
{
	legacy_events_exit();
	datalink_exit();
	for (struct boot_door *d = doors; d < doors + DOOR_COUNT; d++) {
		if (!d->refs || d->owner != curproc->p_pid)
			continue;
		d->flags |= DOOR_REVOKED;
		evchannel_revoke(d);
		if (!d->refs)
			continue;
		d->owner = -1;
		if (d->path[0]) {
			d->path[0] = 0;
			boot_door_close(d);
		}
	}
}

struct boot_door *
named_door(const char *path)
{
	for (struct boot_door *d = doors; d < doors + DOOR_COUNT; d++)
		if (d->path[0] && !strcmp(path, d->path))
			return d;
	return NULL;
}

/* Bind registration to the live attachment, never to a reusable fd. */
int
boot_events(unsigned op, uint32_t path)
{
	static const char name[] = "/var/run/sysevent_door";
	if (op != MODEVENTS_SET_DOOR_UPCALL_FILENAME && op != MODEVENTS_FLUSH)
		return -ENOTSUP;
	if (curproc->p_cred->cr_uid != 0)
		return -EPERM;
	if (op == MODEVENTS_SET_DOOR_UPCALL_FILENAME) {
		char buf[MAXPATHLEN];
		int err = copyinstr((void *)(uintptr_t)path, buf, sizeof (buf), NULL);
		if (err)
			return -err;
		if (strcmp(name, buf))
			return -ENOTSUP;
	}
	struct boot_door *d = named_door(name);
	if (!d || (d->flags & DOOR_REVOKED))
		return -ENOENT;
	if (d->owner != curproc->p_pid)
		return -EPERM;
	if (op == MODEVENTS_SET_DOOR_UPCALL_FILENAME)
		d->event_upcall = 1;
	/* There are no kernel producers or pending events to replay yet. */
	return d->event_upcall ? 0 : -ENXIO;
}

void
door_stat(struct boot_door *d, struct stat64_32 *st)
{
	bzero(st, sizeof (*st));
	st->st_mode = S_IFDOOR | 0600;
	st->st_dev = 6;
	st->st_ino = d->id;
	st->st_nlink = 1;
	bcopy("doorfs", st->st_fstype, 7);
}

int
open_door(struct boot_door *d, unsigned flags)
{
	if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
		return -EEXIST;
	if (flags & O_DIRECTORY)
		return -ENOTDIR;
	int fd = new_door_fd(d);
	if (fd >= 0)
		d->refs++;
	return fd;
}

static int
create(uint32_t pc, uint32_t cookie, unsigned flags)
{
	if ((flags & ~DOOR_CREATE_MASK) ||
	    ((flags & DOOR_UNREF) && (flags & DOOR_UNREF_MULTI)))
		return -EINVAL;
	if (flags & (DOOR_PRIVATE | DOOR_PRIVCREATE | DOOR_KERNEL_ONLY))
		return -ENOTSUP;
	struct boot_door *d = doors;
	while (d != doors + DOOR_COUNT && d->refs)
		d++;
	if (d == doors + DOOR_COUNT)
		return -ENFILE;
	d->id = ++serial;
	d->owner = curproc->p_pid;
	d->pc = pc;
	d->cookie = cookie;
	d->flags = flags;
	d->params[DOOR_PARAM_DATA_MAX] = UINT32_MAX;
	d->params[DOOR_PARAM_DESC_MAX] = (flags & DOOR_REFUSE_DESC) ? 0 : INT32_MAX;
	return open_door(d, 0);
}

__attribute__((export_name("doorControl")))
int
door_control(unsigned op, unsigned a, uint32_t b, uint32_t c)
{
	if (op == DOOR_CREATE)
		return create(a, b, c);
	struct boot_door *d = fd_door(a);
	if (!d)
		return -EBADF;
	int local = d->owner == curproc->p_pid;
	if (op == DOOR_INFO) {
		door_info_t info = {0};
		info.di_target = d->owner;
		info.di_proc = d->pc;
		info.di_data = d->cookie;
		info.di_uniquifier = d->id;
		info.di_attributes = d->flags | (local ? DOOR_LOCAL : 0);
		return -copyout(&info, (void *)(uintptr_t)b, sizeof (info));
	}
	if (d->flags & DOOR_REVOKED)
		return -EBADF;
	if (!local && op != DOOR_GETPARAM)
		return -EPERM;
	if (op == DOOR_REVOKE) {
		d->flags |= DOOR_REVOKED;
		evchannel_revoke(d);
		return boot_close_fd(a);
	}
	if (b < DOOR_PARAM_DESC_MAX || b > DOOR_PARAM_DATA_MIN)
		return -EINVAL;
	if (op == DOOR_GETPARAM) {
		size_t value = d->params[b];
		size_t size = curproc->p_model == DATAMODEL_LP64 ?
		    sizeof (value) : sizeof (uint32_t);
		return -copyout(&value, (void *)(uintptr_t)c, size);
	}
	if (op != DOOR_SETPARAM)
		return -ENOTSUP;
	if (b == DOOR_PARAM_DESC_MAX) {
		if (c > INT32_MAX)
			return -ERANGE;
		if ((d->flags & DOOR_REFUSE_DESC) && c)
			return -ENOTSUP;
	}
	if ((b == DOOR_PARAM_DATA_MIN && c > d->params[DOOR_PARAM_DATA_MAX]) ||
	    (b == DOOR_PARAM_DATA_MAX && c < d->params[DOOR_PARAM_DATA_MIN]))
		return -EINVAL;
	d->params[b] = c;
	return 0;
}

int
detach_door(const char *name, unsigned flags)
{
	struct boot_door *d = named_door(name);
	if (flags || !d)
		return -EINVAL;
	if (d->owner != curproc->p_pid)
		return -EPERM;
	d->path[0] = 0;
	d->event_upcall = 0;
	boot_door_close(d);
	return 0;
}

__attribute__((export_name("attachDoor")))
int
attach_door(uint32_t spec, uint32_t path, unsigned flags, uint32_t type,
    uint32_t data, unsigned len)
{
	char fs[16], name[MAXPATHLEN];
	struct stat64_32 st;
	int fd;
	if (spec || flags != (MS_DATA | MS_NOMNTTAB) || len != sizeof (fd))
		return -ENOTSUP;
	if (copyinstr((void *)(uintptr_t)type, fs, sizeof (fs), NULL) ||
	    copyinstr((void *)(uintptr_t)path, name, sizeof (name), NULL) ||
	    copyin((void *)(uintptr_t)data, &fd, sizeof (fd)))
		return -EFAULT;
	if (strcmp(fs, "namefs") || !ram_path(name))
		return -ENOTSUP;
	struct boot_door *d = fd_door(fd);
	if (!d || (d->flags & DOOR_REVOKED))
		return -EBADF;
	if (d->owner != curproc->p_pid)
		return -EPERM;
	if (d->path[0] || named_door(name))
		return -EBUSY;
	int error = ram_stat(name, NULL, &st);
	if (error)
		return -error;
	bcopy(name, d->path, strlen(name) + 1);
	d->refs++;
	return 0;
}
