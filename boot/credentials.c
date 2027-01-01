/* SMF bootstrap credentials. Private to the cooperative worker. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/cred_impl.h>
#include <sys/procset.h>
#include <sys/task.h>
#include <sys/project.h>
#include <sys/syscall.h>
#include <sys/errno.h>
#include <sys/stat.h>
#include "host.h"
#include "volume.h"

/* Shared mode checks for traversing service directories and ZPL files. */
int
boot_mode_access(uid_t owner, gid_t group, mode_t mode, unsigned bits, int effective)
{
	const cred_t *cr = curproc->p_cred;
	uid_t uid = effective ? cr->cr_uid : cr->cr_ruid;
	if (uid == 0)
		return (bits & 1) && !S_ISDIR(mode) && !(mode & 0111) ? EACCES : 0;
	unsigned shift = 0;
	if (uid == owner) {
		shift = 6;
	} else {
		const credgrp_t *g = cr->cr_grps;
		if ((effective ? cr->cr_gid : cr->cr_rgid) == group)
			shift = 3;
		for (int i = 0; g && i < g->crg_ngroups; i++)
			if (g->crg_groups[i] == group)
				shift = 3;
	}
	return ((mode >> shift) & bits) == bits ? 0 : EACCES;
}

#define NGIDS 64
static struct {
	credgrp_t list;
	gid_t extra[NGIDS - 1];
} gids[BOOT_CHILDREN + 1];
static cred_t children[BOOT_CHILDREN + 1];

/* Task membership is local to this worker. Each slot stores the
 * identity so reusing a parent's slot cannot mutate a surviving child. */
static task_t tasks[BOOT_CHILDREN + 1];
static taskid_t last_task = 1;

void
boot_initial_task(proc_t *p)
{
	p->p_task = &tasks[0];
	p->p_task->tk_tkid = last_task;
	p->p_task->tk_proj = curthread->t_proj;
	p->p_task->tk_zone = p->p_zone;
}

static int
task_call(int op, projid_t project, unsigned flags)
{
	task_t *t = curproc->p_task;
	switch (op) {
	case 0:
		if (project < 0 || (flags & ~TASK_FINAL))
			return -EINVAL;
		if (t->tk_flags & TASK_FINAL)
			return -EACCES;
		if (project != t->tk_proj->kpj_id)
			return -ENOTSUP;
		if (last_task == INT32_MAX)
			return -EAGAIN;
		t->tk_flags = flags;
		t->tk_tkid = ++last_task;
		/* FALLTHROUGH */
	case 1:
		return t->tk_tkid;
	case 2:
		return t->tk_proj->kpj_id;
	default:
		return -ENOTSUP;
	}
}

void
boot_copy_cred(proc_t *p, unsigned index)
{
	cred_t *cr = p->p_cred = &children[index];
	*cr = *curproc->p_cred;
	p->p_task = &tasks[index];
	*p->p_task = *curproc->p_task;
	gids[index] = gids[boot_slot];
	if (cr->cr_grps)
		cr->cr_grps = &gids[index].list;
}

/* Accept requests that leave the bootstrap security flags unchanged.
 * Applying other policies requires support in the image loader. */
static int
check_flags(uint32_t who, unsigned which, uint32_t addr)
{
	procset_t ps;
	secflagdelta_t delta = {0};
	if (copyin((void *)(uintptr_t)who, &ps, sizeof (ps)) ||
	    copyin((void *)(uintptr_t)addr, &delta, __builtin_offsetof(secflagdelta_t, psd_ass_active) +
	    sizeof (delta.psd_ass_active)))
		return -EFAULT;
	if (ps.p_op != POP_AND || ps.p_lidtype != P_PID || ps.p_lid != P_MYID ||
	    ps.p_ridtype != P_ALL || which < PSF_INHERIT || which > PSF_UPPER)
		return -ENOTSUP;
	secflagset_t old = which == PSF_UPPER ? curproc->p_secflags.psf_upper : 0;
	secflagset_t next = delta.psd_ass_active ? delta.psd_assign :
	    (old | delta.psd_add) & ~delta.psd_rem;
	return old == next ? 0 : -ENOTSUP;
}

__attribute__((export_name("methodCred")))
int
method_cred(int call, uint32_t a, uint32_t b, uint32_t c)
{
	cred_t *cr = curproc->p_cred;
	credgrp_t *g = &gids[boot_slot].list;
	gid_t list[NGIDS];
	switch (call) {
	case SYS_tasksys:
		return task_call(a, b, c);
	case SYS_psecflags:
		return check_flags(a, b, c);
	case SYS_setreuid:
	case SYS_setregid:
		/* The bootstrap only implements matched pairs and root no-ops. */
		if (a != b || a == UINT32_MAX) {
			if (cr->cr_uid || cr->cr_gid)
				return -ENOTSUP;
			return (a == 0 || a == UINT32_MAX) &&
			    (b == 0 || b == UINT32_MAX) ? 0 : -ENOTSUP;
		}
		/* FALLTHROUGH */
	case SYS_setuid:
	case SYS_setgid: {
		/* __init_daemon_priv drops all three IDs. A process without
		 * proc_setid can only select its own real or saved ID. */
		if (a > MAXUID)
			return -EINVAL;
		int privileged = priv_ismember(&CR_OEPRIV(cr), PRIV_PROC_SETID);
		if (call == SYS_setgid || call == SYS_setregid) {
			if (!privileged && a != cr->cr_rgid &&
			    (call == SYS_setregid || a != cr->cr_sgid))
				return -EPERM;
			if (privileged)
				cr->cr_rgid = cr->cr_sgid = a;
			cr->cr_gid = a;
		} else {
			if (!privileged && a != cr->cr_ruid &&
			    (call == SYS_setreuid || a != cr->cr_suid))
				return -EPERM;
			if (privileged)
				cr->cr_ruid = cr->cr_suid = a;
			cr->cr_uid = a;
			priv_reset_PA(cr, B_TRUE);
		}
		if (a)
			curproc->p_flag |= SUGID;
		return 0;
	}
	case SYS_setegid:
	case SYS_seteuid:
		if (a > MAXUID)
			return -EINVAL;
		if (cr->cr_uid)
			return -EPERM;
		if (call == SYS_setegid)
			cr->cr_gid = a;
		else
			cr->cr_uid = a;
		if (a)
			curproc->p_flag |= SUGID;
		return 0;
	case SYS_setgroups:
		if (cr->cr_uid)
			return -EPERM;
		if (a > NGIDS)
			return -EINVAL;
		if (a && copyin((void *)(uintptr_t)b, list, a * sizeof (gid_t)))
			return -EFAULT;
		for (unsigned i = 0; i < a; i++)
			if ((uint32_t)list[i] > MAXUID)
				return -EINVAL;
		bcopy(list, g->crg_groups, a * sizeof (gid_t));
		g->crg_ref = 1;
		g->crg_ngroups = a;
		cr->cr_grps = a ? g : NULL;
		return 0;
	case SYS_getgroups:
		if ((int)a < 0 || (a && a < g->crg_ngroups))
			return -EINVAL;
		if (a && g->crg_ngroups && copyout(g->crg_groups, (void *)(uintptr_t)b,
		    g->crg_ngroups * sizeof (gid_t)))
			return -EFAULT;
		return g->crg_ngroups;
	default:
		return -ENOSYS;
	}
}
