/* MODEVENTS registration uses a separate namespace from /dev/sysevent.
 * libsysevent uses the returned ID as the subscriber's door basename. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/cred_impl.h>
#include <sys/errno.h>
#include <sys/sysevent.h>
#include <sys/sysevent_impl.h>
#include <sys/sysevent/eventdefs.h>
#include <sys/door.h>
#include "doors.h"

_Static_assert(sizeof (se_pubsub_t) == 20, "legacy event registration ABI");

static struct registration {
	pid_t owner;
	int bound;
	unsigned door_id;
} subscribers[MAX_SUBSCRIBERS];

void
legacy_events_exit(void)
{
	for (unsigned i = 0; i < MAX_SUBSCRIBERS; i++)
		if (subscribers[i].owner == curproc->p_pid)
			bzero(&subscribers[i], sizeof (subscribers[i]));
}

/* The subscriber attaches its door before registering event classes.
 * Resolve by basename and verify identity on every delivery. */
static struct boot_door *
subscriber_door(unsigned id)
{
	char path[] = "/var/run/sysevent_channels/syseventd_channel/000";
	char *p = path + sizeof (path) - 4;
	if (id >= 100)
		*p++ = '0' + id / 100;
	if (id >= 10)
		*p++ = '0' + id / 10 % 10;
	*p++ = '0' + id % 10;
	*p = 0;
	struct boot_door *d = named_door(path);
	if (!d || (d->flags & DOOR_REVOKED) || d->owner != subscribers[id - 1].owner)
		return NULL;
	return d;
}

struct boot_door *
legacy_listener(const char *class)
{
	if (strcmp(class, EC_ZONE))
		return NULL;
	for (unsigned i = 0; i < MAX_SUBSCRIBERS; i++) {
		if (!subscribers[i].door_id)
			continue;
		struct boot_door *d = subscriber_door(i + 1);
		if (d && d->id == subscribers[i].door_id)
			return d;
	}
	return NULL;
}

static int
register_zone(unsigned id, uint32_t data, unsigned n)
{
	if (!id || id > MAX_SUBSCRIBERS || !subscribers[id - 1].bound ||
	    subscribers[id - 1].owner != curproc->p_pid)
		return -ENOENT;
	struct boot_door *door = subscriber_door(id);
	if (!door)
		return -EBADF;
	uint64_t bytes[1024 / 8]; /* libsysevent MAX_SUBSCRIPTION_SZ */
	if (!n || n > sizeof (bytes))
		return -EINVAL;
	if (copyin((void *)(uintptr_t)data, bytes, n))
		return -EFAULT;
	nvlist_t *list;
	int error = nvlist_unpack((char *)bytes, n, &list, KM_NOSLEEP);
	if (error)
		return -error;
	nvpair_t *pair = nvlist_next_nvpair(list, NULL);
	char **names;
	uint_t count;
	int supported = pair && !nvlist_next_nvpair(list, pair) &&
	    !strcmp(nvpair_name(pair), EC_ZONE) &&
	    !nvpair_value_string_array(pair, &names, &count) &&
	    count == 1 && !strcmp(names[0], EC_SUB_ALL);
	nvlist_free(list);
	if (!supported)
		return -ENOTSUP;
	if (legacy_listener(EC_ZONE))
		return -EBUSY;
	subscribers[id - 1].door_id = door->id;
	return 0;
}

int
legacy_registration(uint32_t name, uint32_t data, uint32_t params)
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
	if (args.ps_channel_name_len != sizeof (channel) || (args.ps_buflen && args.ps_op != SE_REGISTER))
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
	case SE_REGISTER:
		return register_zone(args.ps_id, data, args.ps_buflen);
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
		owned->door_id = 0;
		owned->bound = 0;
		return 0;
	default:
		return -ENOTSUP;
	}
}
