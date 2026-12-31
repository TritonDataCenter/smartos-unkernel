/* Single-zone control endpoint. No MAC providers are attached yet. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/errno.h>
#include <sys/door.h>
#include <sys/dld_ioc.h>
#include <sys/dld.h>
#include <sys/dls_mgmt.h>
#include "doors.h"
#include "datalink.h"

static struct boot_door *management;

int
datalink_stat(const char *name, struct stat64_32 *st)
{
	if (strcmp(name, "/dev/dld"))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = DLD_CONTROL;
	st->st_nlink = 1;
	st->st_mode = S_IFCHR | 0600;
	return 1;
}

void
datalink_exit(void)
{
	if (management && management->owner == curproc->p_pid) {
		boot_door_close(management);
		management = NULL;
	}
}

int
datalink_ioctl(unsigned cmd, uint32_t arg)
{
	if (cmd != DLDIOC_DOORSERVER)
		return -ENOTSUP;
	dld_ioc_door_t request;
	if (copyin((void *)(uintptr_t)arg, &request, sizeof (request)))
		return -EFAULT;
	if (management && management->owner != curproc->p_pid)
		return -EPERM;
	if (request.did_start_door == B_FALSE) {
		datalink_exit();
		return 0;
	}
	if (request.did_start_door != B_TRUE)
		return -EINVAL;
	struct boot_door *door = named_door(DLMGMT_DOOR);
	if (!door || (door->flags & DOOR_REVOKED))
		return -ENOENT;
	if (door->owner != curproc->p_pid)
		return -EPERM;
	datalink_exit();
	door->refs++;
	management = door;
	return 0;
}
