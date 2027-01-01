/* Bounded global-zone event channel names. One binding per open file
 * description, shared by fork and dup. One synchronous subscription per channel. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/stat.h>
#include <sys/proc.h>
#include <sys/zone.h>
#include <sys/stddef.h>
#include <sys/cred_impl.h>
#include <sys/errno.h>
#include <sys/sysevent.h>
#include <sys/sysevent_impl.h>
#include <sys/door.h>
#include "doors.h"
#include "evchannel.h"
#include "sessions.h"

_Static_assert(sizeof (sev_bind_args_t) == 16, "event bind ABI");
_Static_assert(sizeof (sev_chandata_args_t) == 24, "event query ABI");
_Static_assert(offsetof(sev_chinfo_t, cd_subinfo) == 64, "event channel header");

/* zone_init owns a permanent binding to the zone status channel. */
#define CHANNELS 16
static struct boot_channel {
	char name[MAX_CHNAME_LEN];
	unsigned bindings;
	time_t created;
	gid_t group;
	struct subscription {
		struct boot_channel **binding;
		struct boot_door *door;
		char sid[MAX_SUBID_LEN], filter[MAX_CLASS_LEN];
	} sub;
} channels[CHANNELS] = {{ .name = ZONE_EVENT_CHANNEL, .bindings = 1 }};

int
evchannel_stat(const char *path, struct stat64_32 *st)
{
	if (strcmp(path, DEVSYSEVENT) && strcmp(path, DEVICESYSEVENT))
		return 0;
	bzero(st, sizeof (*st));
	st->st_dev = 3;
	st->st_ino = st->st_rdev = BOOT_SYSEVENT;
	st->st_gid = 3; /* sys, from the Intel sysevent minor_perm */
	st->st_mode = S_IFCHR | 0600;
	st->st_mtim.tv_sec = session_boot_time();
	st->st_nlink = 1;
	return 1;
}

static void
unsubscribe(struct subscription *s)
{
	boot_door_close(s->door);
	bzero(s, sizeof (*s));
}

void
evchannel_revoke(struct boot_door *door)
{
	for (unsigned i = 0; i < CHANNELS; i++)
		if (channels[i].sub.door == door)
			unsubscribe(&channels[i].sub);
}

void
evchannel_close(struct boot_channel **binding)
{
	struct boot_channel *ch = *binding;
	if (!ch)
		return;
	if (ch->sub.binding == binding)
		unsubscribe(&ch->sub);
	if (--ch->bindings == 0)
		bzero(ch, sizeof (*ch));
}

static int
lookup_channel(sev_box_t box, int create, struct boot_channel **out)
{
	char name[MAX_CHNAME_LEN];
	if (box.len < 2 || box.len > sizeof (name))
		return -EINVAL;
	if (box.name > UINT32_MAX ||
	    copyin((void *)(uintptr_t)box.name, name, box.len))
		return -EFAULT;
	if (name[box.len - 1])
		return -EINVAL;
	for (unsigned i = 0; i < box.len - 1; i++) {
		char c = name[i];
		if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
		    !(c >= '0' && c <= '9') && c != '.' && c != ':' && c != '-' && c != '_')
			return -EINVAL;
	}
	struct boot_channel *empty = NULL;
	for (unsigned i = 0; i < CHANNELS; i++) {
		if (!strcmp(channels[i].name, name)) {
			*out = &channels[i];
			return 0;
		}
		if (!empty && !channels[i].bindings)
			empty = &channels[i];
	}
	if (!create)
		return -ENOENT;
	if (!empty)
		return -ENOMEM;
	bcopy(name, empty->name, box.len);
	empty->created = gethrestime_sec();
	empty->group = curproc->p_cred->cr_gid;
	*out = empty;
	return 0;
}

static int
copy_label(sev_box_t box, char *name, size_t limit)
{
	if (box.len < 2 || box.len > limit)
		return -EINVAL;
	if (box.name > UINT32_MAX ||
	    copyin((void *)(uintptr_t)box.name, name, box.len))
		return -EFAULT;
	for (unsigned i = 0; i < box.len - 1; i++)
		if (name[i] < ' ' || name[i] > '~')
			return -EINVAL;
	return name[box.len - 1] ? -EINVAL : 0;
}

static int
subscribe(struct boot_channel **binding, uint32_t addr)
{
	sev_subscribe_args_t args;
	if (copyin((void *)(uintptr_t)addr, &args, sizeof (args)))
		return -EFAULT;
	if (args.flags)
		return -ENOTSUP;
	struct subscription sub = { .binding = binding };
	int error = copy_label(args.sid, sub.sid, sizeof (sub.sid));
	if (error)
		return error;
	if (args.class_info.len) {
		error = copy_label(args.class_info, sub.filter, sizeof (sub.filter));
		if (error)
			return error;
		for (char *c = sub.filter; *c; c++)
			if (*c == '*')
				return -ENOTSUP;
	}
	sub.door = fd_door(args.door_desc);
	if (!sub.door || (sub.door->flags & DOOR_REVOKED))
		return -EBADF;
	if (sub.door->owner != curproc->p_pid)
		return -EPERM;
	struct subscription *s = &(*binding)->sub;
	if (s->door)
		return !strcmp(s->sid, sub.sid) ? -EEXIST : -EBUSY;
	sub.door->refs++;
	*s = sub;
	return 0;
}

static int
remove_subscriber(struct boot_channel **binding, uint32_t addr)
{
	sev_unsubscribe_args_t args;
	if (copyin((void *)(uintptr_t)addr, &args, sizeof (args)))
		return -EFAULT;
	struct subscription *s = &(*binding)->sub;
	if (s->binding != binding || s->door->owner != curproc->p_pid)
		return -ENOENT;
	if (args.sid.len) {
		char sid[MAX_SUBID_LEN];
		int error = copy_label(args.sid, sid, sizeof (sid));
		if (error)
			return error;
		if (strcmp(sid, s->sid))
			return -ENOENT;
	}
	unsubscribe(s);
	return 0;
}

static int
channel_query(unsigned op, uint32_t address)
{
	sev_chandata_args_t args;
	if (copyin((void *)(uintptr_t)address, &args, sizeof (args)))
		return -EFAULT;
	if (args.out_data.len > EVCH_MAX_DATA_SIZE)
		return -EINVAL;
	if (args.out_data.name > UINT32_MAX)
		return -EFAULT;
	void *dst = (void *)(uintptr_t)args.out_data.name;
	if (op == (SEV_CHANNAMES)) {
		char names[CHANNELS * MAX_CHNAME_LEN + 1];
		size_t n = 0;
		if (!args.out_data.len)
			return -EINVAL;
		for (unsigned i = 0; i < CHANNELS; i++) {
			if (!channels[i].bindings)
				continue;
			size_t bytes = strlen(channels[i].name) + 1;
			bcopy(channels[i].name, names + n, bytes);
			n += bytes;
		}
		if (n >= args.out_data.len)
			return -EOVERFLOW;
		names[n++] = 0;
		return copyout(names, dst, n) ? -EFAULT : 0;
	}
	struct boot_channel *ch;
	int error = lookup_channel(args.in_data, 0, &ch);
	if (error)
		return error;
	uint64_t storage[(sizeof (sev_chinfo_t) + MAX_SUBID_LEN + MAX_CLASS_LEN + 7) / 8] = {0};
	sev_chinfo_t *info = (void *)storage;
	*info = (sev_chinfo_t){
		.cd_maxsub = 1, .cd_nsub = ch->sub.door != NULL,
		.cd_suboffs = offsetof(sev_chinfo_t, cd_subinfo),
		.cd_ctime = ch == channels ? session_boot_time() : ch->created,
		.cd_gid = ch->group, .cd_maxbinds = EVCH_MAX_BINDS_PER_CHANNEL,
		.cd_nbinds = ch->bindings
	};
	unsigned size = info->cd_suboffs;
	if (ch->sub.door) {
		sev_subinfo_t *s = info->cd_subinfo;
		unsigned id = strlen(ch->sub.sid) + 1;
		unsigned filter = strlen(ch->sub.filter) + 1;
		s->sb_stroff = offsetof(sev_subinfo_t, sb_strings);
		s->sb_clnamoff = id;
		s->sb_nextoff = SE_ALIGN(s->sb_stroff + id + filter);
		s->sb_pid = ch->sub.door->owner;
		s->sb_active = 1;
		char *strings = (char *)storage + size + s->sb_stroff;
		bcopy(ch->sub.sid, strings, id);
		bcopy(ch->sub.filter, strings + id, filter);
		size += s->sb_nextoff;
	}
	if (args.out_data.len < size)
		return -EOVERFLOW;
	return copyout(storage, dst, size) ? -EFAULT : 0;
}

int
evchannel_ioctl(struct boot_channel **binding, unsigned op, uint32_t address)
{
	if (curproc->p_cred->cr_uid)
		return -EACCES;
	if (op == (SEV_CHANNAMES) || op == (SEV_CHANDATA))
		return channel_query(op, address);
	if (op == (SEV_CHAN_OPEN)) {
		sev_bind_args_t args;
		if (*binding)
			return -EBUSY;
		if (copyin((void *)(uintptr_t)address, &args, sizeof (args)))
			return -EFAULT;
		if (args.flags & ~EVCH_B_FLAGS)
			return -EINVAL;
		if (args.flags & ~EVCH_CREAT)
			return -ENOTSUP;
		struct boot_channel *ch;
		int error = lookup_channel(args.chan_name, args.flags & EVCH_CREAT, &ch);
		if (error)
			return error;
		if (ch->bindings >= EVCH_MAX_BINDS_PER_CHANNEL)
			return -ENOMEM;
		ch->bindings++;
		*binding = ch;
		return 0;
	}
	if (op < (SEV_PUBLISH) || op > (SEV_GETPROPNVL))
		return -EINVAL;
	if (!*binding)
		return -ENXIO;
	if (op == (SEV_SUBSCRIBE))
		return subscribe(binding, address);
	if (op == (SEV_UNSUBSCRIBE))
		return remove_subscriber(binding, address);
	if (op == (SEV_PUBLISH))
		return evchannel_publish((*binding)->sub.door, (*binding)->sub.filter, address);
	return -ENOTSUP;
}
