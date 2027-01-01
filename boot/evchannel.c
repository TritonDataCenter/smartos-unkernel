/* Bounded global-zone event channel names. One binding per open file
 * description, shared by fork and dup. No event delivery or queues yet. */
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

void
evchannel_close(struct boot_channel *ch)
{
	if (ch && --ch->bindings == 0)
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
	/* The empty subscriber list has no trailing records. Queue and
	 * subscriber capacities stay zero until delivery exists. */
	sev_chinfo_t info = {
		.cd_suboffs = offsetof(sev_chinfo_t, cd_subinfo),
		.cd_ctime = ch == channels ? session_boot_time() : ch->created,
		.cd_gid = ch->group, .cd_maxbinds = EVCH_MAX_BINDS_PER_CHANNEL,
		.cd_nbinds = ch->bindings
	};
	if (args.out_data.len < info.cd_suboffs)
		return -EOVERFLOW;
	return copyout(&info, dst, info.cd_suboffs) ? -EFAULT : 0;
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
	/* Never acknowledge a subscription or discard a published event. */
	return *binding ? -ENOTSUP : -ENXIO;
}
