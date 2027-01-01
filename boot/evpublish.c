/* Validate a contiguous libsysevent record before dispatching it.
 * No address owned by the publisher may reach the subscriber. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/cred_impl.h>
#include <sys/sysevent.h>
#include <sys/sysevent_impl.h>
#include <sys/sysevent/eventdefs.h>
#include <sys/fs/zfs.h>
#include <sys/stddef.h>
#include "doors.h"
#include "evchannel.h"

static uint64_t sequence;

/* libsysevent pads each string to the next 64-bit boundary. */
static int
field_end(const char *data, unsigned offset, unsigned size, unsigned limit)
{
	for (unsigned i = 0; i < limit && offset + i < size; i++)
		if (!data[offset + i])
			return SE_ALIGN(offset + i + 1);
	return -1;
}

static int
post(struct boot_door *door, const char *filter, uint64_t ptr, unsigned n, uint32_t eid)
{
	if (n > MAX_EV_SIZE_LEN)
		return -EOVERFLOW;
	if (n < sizeof (sysevent_hdr_t) + 24)
		return -EINVAL;
	uint64_t buffer[(MAX_EV_SIZE_LEN + 7) / 8];
	char *bytes = (char *)buffer;
	if (ptr > UINT32_MAX ||
	    copyin((void *)(uintptr_t)ptr, bytes, n))
		return -EFAULT;
	sysevent_impl_t *ev = (void *)bytes;
	if (SE_VERSION(ev) != SYS_EVENT_VERSION || SE_ATTR_PTR(ev) ||
	    SE_PAYLOAD_SZ(ev) != (int)n - (int)sizeof (*ev) ||
	    field_end(bytes, offsetof(sysevent_impl_t, se_class_name), n,
	    MAX_CLASS_LEN) != SE_SUBCLASS_OFF(ev) ||
	    field_end(bytes, SE_SUBCLASS_OFF(ev), n, MAX_SUBCLASS_LEN) != SE_PUB_OFF(ev))
		return -EINVAL;
	int end = field_end(bytes, SE_PUB_OFF(ev), n, MAX_PUB_LEN);
	if (end < 0 || end > n || SE_FLAG(ev) != (end == n ? 0 : SE_PACKED_BUF))
		return -EINVAL;
	if (end < n) {
		nvlist_t *attrs;
		int error = nvlist_unpack(bytes + end, n - end, &attrs, KM_NOSLEEP);
		if (error)
			return -error;
		nvlist_free(attrs);
	}
	if (!filter) {
		door = legacy_listener(SE_CLASS_NAME(ev), SE_SUBCLASS_NAME(ev));
		if (!door)
			return -ENOTSUP;
	} else if (!door || (filter[0] && strcmp(filter, SE_CLASS_NAME(ev)))) {
		return 0;
	}
	SE_TIME(ev) = gethrtime();
	SE_SEQ(ev) = ++sequence;
	if (eid && copyout(&ev->se_header.se_id, (void *)(uintptr_t)eid,
	    sizeof (sysevent_id_t)))
		return -EFAULT;
	return begin_event(door, bytes, n);
}

int
legacy_post(uint32_t ptr, uint32_t n, uint32_t eid)
{
	if (curproc->p_cred->cr_uid)
		return -EPERM;
	return post(NULL, NULL, ptr, n, eid);
}

int
evchannel_publish(struct boot_door *door, const char *filter, uint32_t addr)
{
	sev_publish_args_t arg;
	if (copyin((void *)(uintptr_t)addr, &arg, sizeof (arg)))
		return -EFAULT;
	unsigned flags = arg.flags & ~EVCH_QWAIT;
	if (flags != EVCH_SLEEP && flags != EVCH_NOSLEEP)
		return -EINVAL;
	return post(door, filter, arg.ev.name, arg.ev.len, 0);
}

/* The browser's libzpool runs outside the kernel, so spa_event_notify
 * cannot post history. Report committed dataset mutations here. Delivery
 * is best effort and must never turn a successful ioctl into a retry. */
int
zfs_history_event(const char *dataset, const char *action)
{
	struct boot_door *door = legacy_listener(EC_ZFS, ESC_ZFS_HISTORY_EVENT);
	if (!door)
		return 0;
	nvlist_t *attrs;
	if (nvlist_alloc(&attrs, NV_UNIQUE_NAME, KM_NOSLEEP))
		return 0;
	uint64_t record[256] = {0};
	sysevent_impl_t *ev = (void *)record;
	SE_TIME(ev) = gethrtime();
	SE_SEQ(ev) = ++sequence;
	SE_FLAG(ev) = SE_PACKED_BUF;
	bcopy(EC_ZFS, SE_CLASS_NAME(ev), sizeof (EC_ZFS));
	SE_SUBCLASS_OFF(ev) = sizeof (sysevent_hdr_t) + SE_ALIGN(sizeof (EC_ZFS));
	bcopy(ESC_ZFS_HISTORY_EVENT, SE_SUBCLASS_NAME(ev), sizeof (ESC_ZFS_HISTORY_EVENT));
	SE_PUB_OFF(ev) = SE_SUBCLASS_OFF(ev) + SE_ALIGN(sizeof (ESC_ZFS_HISTORY_EVENT));
	static const char publisher[] = SUNW_KERN_PUB "zfs";
	bcopy(publisher, SE_PUB_NAME(ev), sizeof (publisher));
	size_t offset = SE_ATTR_OFF(ev), n;
	char *dst = (char *)record + offset;
	int pid = 0;
	if (!nvlist_add_string(attrs, ZFS_EV_POOL_NAME, "zones") &&
	    !nvlist_add_string(attrs, ZFS_EV_HIST_DSNAME, dataset) &&
	    !nvlist_add_string(attrs, ZFS_EV_HIST_INT_NAME, action) &&
	    !nvlist_add_uint64(attrs, ZFS_EV_HIST_TIME, gethrestime_sec()) &&
	    !nvlist_size(attrs, &n, NV_ENCODE_NATIVE) && n <= sizeof (record) - offset &&
	    !nvlist_pack(attrs, &dst, &n, NV_ENCODE_NATIVE, KM_NOSLEEP)) {
		SE_PAYLOAD_SZ(ev) = offset + n - sizeof (*ev);
		pid = begin_event(door, record, offset + n);
	}
	nvlist_free(attrs);
	return pid > 0 ? pid : 0;
}
