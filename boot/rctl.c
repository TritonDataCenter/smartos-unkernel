/* The initial global zone has a single privileged CPU share allocation
 * and a fixed system ceiling, matching zone_cpu_shares_ops in zone.c. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/cred_impl.h>
#include <sys/zone.h>
#include <sys/fss.h>
#include <sys/rctl_impl.h>

#define SHARES "zone.cpu-shares"
#define CPU_FLAGS (RCTL_GLOBAL_SIGNAL_NEVER | RCTL_GLOBAL_DENY_NEVER | \
    RCTL_GLOBAL_NOBASIC | RCTL_GLOBAL_COUNT | RCTL_GLOBAL_SYSLOG_NEVER)

static int
get_shares(unsigned flags, const void *old, void *out)
{
	uint32_t shares = curproc->p_zone->zone_shares;
	rctl_opaque_t value = {
		.rcq_value = shares,
		.rcq_enforced_value = shares,
		.rcq_privilege = RCPRIV_PRIVILEGED,
		.rcq_local_recipient_pid = -1,
		.rcq_global_flagaction = CPU_FLAGS
	};
	if (flags == RCTL_NEXT) {
		rctl_opaque_t prev;
		if (copyin(old, &prev, sizeof (prev)))
			return -EFAULT;
		if (prev.rcq_privilege != RCPRIV_PRIVILEGED || prev.rcq_value != shares)
			return -ENOENT;
		value.rcq_value = value.rcq_enforced_value = FSS_MAXSHARES;
		value.rcq_privilege = RCPRIV_SYSTEM;
		value.rcq_local_flagaction = RCTL_LOCAL_MAXIMAL;
	} else if (flags == RCTL_USAGE) {
		value = (rctl_opaque_t){ .rcq_value = shares };
	} else if (flags != RCTL_FIRST) {
		return -EINVAL;
	}
	return -copyout(&value, out, sizeof (value));
}

__attribute__((export_name("resourceControl")))
int
resource_control(unsigned op, uint32_t addr, uint32_t prev, uint32_t next,
    uint32_t len, unsigned flags)
{
	void *old = (void *)(uintptr_t)prev, *out = (void *)(uintptr_t)next;
	if (op == 2) { /* rctl_walk */
		if (len >= sizeof (SHARES) && copyout(SHARES, old, sizeof (SHARES)))
			return -EFAULT;
		return sizeof (SHARES);
	}
	char name[MAXPATHLEN];
	if (copyinstr((void *)(uintptr_t)addr, name, sizeof (name), NULL))
		return -EFAULT;
	if (strcmp(name, SHARES))
		return op == 3 ? -ESRCH : -EINVAL;
	if (op == 3 && flags == RCTLCTL_GET) {
		rctl_opaque_t info = { .rcq_global_flagaction = CPU_FLAGS };
		return -copyout(&info, old, sizeof (info));
	}
	if (op == 0)
		return get_shares(flags, old, out);
	if (op != 1 || flags != RCTL_REPLACE)
		return -ENOTSUP;
	cred_t *cr = curproc->p_cred;
	if (!priv_ismember(&CR_OEPRIV(cr), PRIV_SYS_RESOURCE))
		return -EACCES;
	rctl_opaque_t from, to;
	if (copyin(old, &from, sizeof (from)) || copyin(out, &to, sizeof (to)))
		return -EFAULT;
	if (from.rcq_privilege != RCPRIV_PRIVILEGED ||
	    from.rcq_value != curproc->p_zone->zone_shares)
		return -ENOENT;
	if (to.rcq_privilege != RCPRIV_PRIVILEGED ||
	    to.rcq_local_flagaction != RCTL_LOCAL_NOACTION ||
	    to.rcq_value > FSS_MAXSHARES)
		return -EINVAL;
	curproc->p_zone->zone_shares = to.rcq_value;
	return 0;
}
