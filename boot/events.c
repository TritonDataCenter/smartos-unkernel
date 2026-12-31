/* Bounded process-contract bundle. Critical events remain visible to
 * reset readers until acknowledged by the contract holder. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/contract_impl.h>
#include <sys/contract/process.h>
#include <sys/ctfs.h>
#include <sys/errno.h>
#include <sys/nvpair.h>
#include "contracts.h"

#define EVENT_COUNT 64
static struct record {
	pid_t holder, pid;
	ctid_t id;
	ctevid_t seq;
	unsigned type, flags;
	int status;
} queue[EVENT_COUNT];
static ctevid_t sequence;

void
boot_event_post(pid_t holder, ctid_t id, unsigned type, unsigned flags, int status)
{
	struct record *r = &queue[sequence % EVENT_COUNT];
	*r = (struct record){ holder, curproc->p_pid, id, ++sequence, type, flags, status };
}

/* Native nvpair layout for the two scalar fields of a process exit. */
static unsigned
scalar(uint8_t *buf, const char *key, data_type_t type, uint32_t value)
{
	nvpair_t *pair = (nvpair_t *)buf;
	pair->nvp_name_sz = strlen(key) + 1;
	pair->nvp_type = type;
	pair->nvp_value_elem = 1;
	pair->nvp_size = NV_ALIGN(sizeof (*pair) + pair->nvp_name_sz) + NV_ALIGN(sizeof (value));
	bcopy(key, NVP_NAME(pair), pair->nvp_name_sz);
	bcopy(&value, NVP_VALUE(pair), sizeof (value));
	return pair->nvp_size;
}

int
boot_event_read(unsigned cmd, uint64_t *cursor, void *arg)
{
	if (cmd == CT_ERESET) {
		*cursor = 0;
		return 0;
	}
	if (cmd != CT_ECRECV && cmd != CT_ERECV)
		return -ENOTTY;
	struct record *next = NULL;
	for (struct record *r = queue; r < queue + EVENT_COUNT; r++)
		if (r->holder == curproc->p_pid && r->seq > *cursor &&
		    !(r->flags & CTE_ACK) && !(cmd == CT_ECRECV && (r->flags & CTE_INFO)) &&
		    (!next || r->seq < next->seq))
			next = r;
	if (!next)
		return -EAGAIN;
	ct_event32_t ev;
	if (copyin(arg, &ev, sizeof (ev)))
		return -EFAULT;
	uint32_t capacity = ev.ctev_nbytes;
	ev.ctev_id = next->id;
	ev.ctev_evid = next->seq;
	ev.ctev_type = next->type;
	ev.ctev_cttype = CTT_PROCESS;
	ev.ctev_flags = next->flags;
	ev.ctev_nbytes = ev.ctev_goffset = 0;
	if (next->type == CT_PR_EV_EXIT) {
		uint32_t words[32] = { NV_ENCODE_NATIVE | (1U << 8), NV_VERSION, NV_UNIQUE_NAME };
		uint8_t *buf = (uint8_t *)words;
		unsigned n = 12;
		n += scalar(buf + n, CTPE_PID, DATA_TYPE_UINT32, next->pid);
		n += scalar(buf + n, CTPE_EXITSTATUS, DATA_TYPE_INT32, next->status);
		ev.ctev_nbytes = ev.ctev_goffset = n + 4;
		if (capacity >= ev.ctev_nbytes &&
		    copyout(buf, (void *)(uintptr_t)ev.ctev_buffer, ev.ctev_nbytes))
			return -EFAULT;
	}
	if (copyout(&ev, arg, sizeof (ev)))
		return -EFAULT;
	if (capacity >= ev.ctev_nbytes)
		*cursor = next->seq;
	return 0;
}

int
boot_event_ack(ctid_t id, void *arg)
{
	ctevid_t seq;
	if (copyin(arg, &seq, sizeof (seq)))
		return -EFAULT;
	for (struct record *r = queue; r < queue + EVENT_COUNT; r++)
		if (r->holder == curproc->p_pid && r->id == id && r->seq == seq) {
			r->flags |= CTE_ACK;
			return 0;
		}
	return -ESRCH;
}
