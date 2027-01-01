/* MODEVENTS registration uses a separate namespace from /dev/sysevent.
 * libsysevent uses the returned ID as the subscriber's door basename. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/cred_impl.h>
#include <sys/errno.h>
#include <sys/sysevent.h>
#include <sys/sysevent_impl.h>
#include "doors.h"

_Static_assert(sizeof (se_pubsub_t) == 20, "legacy event registration ABI");

static struct registration {
	pid_t owner;
	int bound;
} subscribers[MAX_SUBSCRIBERS];

void
legacy_events_exit(void)
{
	for (unsigned i = 0; i < MAX_SUBSCRIBERS; i++)
		if (subscribers[i].owner == curproc->p_pid)
			bzero(&subscribers[i], sizeof (subscribers[i]));
}

int
legacy_registration(uint32_t name, uint32_t params)
{
	static const char channel[] = "syseventd_channel";
	char buf[sizeof (channel)];
	se_pubsub_t args;
	void *user = (void *)(uintptr_t)params;
	pid_t pid = curproc->p_pid;
	if (!pid || curproc->p_cred->cr_uid)
		return -EPERM;
	if (copyin(user, &args, sizeof (args)))
		return -EFAULT;
	if (!args.ps_channel_name_len)
		return -EINVAL;
	if (args.ps_channel_name_len != sizeof (channel) || args.ps_buflen)
		return -ENOTSUP;
	if (copyin((void *)(uintptr_t)name, buf, sizeof (buf)))
		return -EFAULT;
	if (buf[sizeof (buf) - 1] || strcmp(buf, channel) || args.ps_type != SUBSCRIBER)
		return -ENOTSUP;

	/* One slot per open. Close an unbound handle first, since CLOSE
	 * carries no handle ID. Never accept a class without delivery. */
	struct registration *free_slot = NULL, *idle = NULL, *owned = NULL;
	for (unsigned i = 0; i < MAX_SUBSCRIBERS; i++) {
		struct registration *s = &subscribers[i];
		if (!s->owner && !free_slot)
			free_slot = s;
		if (s->owner == pid) {
			owned = s;
			if (!s->bound && !idle)
				idle = s;
		}
	}
	switch (args.ps_op) {
	case SE_OPEN_REGISTRATION:
		if (!free_slot)
			return -EBUSY;
		free_slot->owner = pid;
		return 0;
	case SE_CLOSE_REGISTRATION:
		if (!owned)
			return -ENOENT;
		if (idle)
			owned = idle;
		bzero(owned, sizeof (*owned));
		return 0;
	case SE_BIND_REGISTRATION:
		if (!idle)
			return owned ? -EBUSY : -ENOENT;
		args.ps_id = (uint32_t)(idle - subscribers) + 1;
		if (copyout(&args, user, sizeof (args)))
			return -EFAULT;
		idle->bound = 1;
		return 0;
	case SE_UNBIND_REGISTRATION:
		if (!args.ps_id || args.ps_id > MAX_SUBSCRIBERS)
			return -EINVAL;
		owned = &subscribers[args.ps_id - 1];
		if (owned->owner != pid || !owned->bound)
			return -ENOENT;
		owned->bound = 0;
		return 0;
	default:
		return -ENOTSUP;
	}
}
