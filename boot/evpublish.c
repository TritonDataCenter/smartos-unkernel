/* Validate a contiguous libsysevent record before dispatching it.
 * No address owned by the publisher may reach the subscriber. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysevent.h>
#include <sys/sysevent_impl.h>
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

int
evchannel_publish(struct boot_door *door, const char *filter, uint32_t addr)
{
	sev_publish_args_t arg;
	if (copyin((void *)(uintptr_t)addr, &arg, sizeof (arg)))
		return -EFAULT;
	unsigned flags = arg.flags & ~EVCH_QWAIT;
	if (flags != EVCH_SLEEP && flags != EVCH_NOSLEEP)
		return -EINVAL;
	unsigned n = arg.ev.len;
	if (n > MAX_EV_SIZE_LEN)
		return -EOVERFLOW;
	if (n < sizeof (sysevent_hdr_t) + 24)
		return -EINVAL;
	uint64_t buffer[(MAX_EV_SIZE_LEN + 7) / 8];
	char *bytes = (char *)buffer;
	if (arg.ev.name > UINT32_MAX ||
	    copyin((void *)(uintptr_t)arg.ev.name, bytes, n))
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
	if (!door || (filter[0] && strcmp(filter, SE_CLASS_NAME(ev))))
		return 0;
	SE_TIME(ev) = gethrtime();
	SE_SEQ(ev) = ++sequence;
	return begin_event(door, bytes, n);
}
