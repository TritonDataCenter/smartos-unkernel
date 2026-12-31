/* Run each fork child before resuming the parent. The worker owns one
 * active LWP at a time. Address spaces are separate kwemu instances. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/cpuvar.h>
#include <sys/errno.h>
#include <sys/fork.h>
#include <sys/session.h>
#include <sys/pgrpsys.h>
#include <sys/wait.h>
#include <vm/as.h>

#include "host.h"
#include "contracts.h"
#include "doors.h"
extern void fork_files(unsigned), restore_files(unsigned);
extern char canonical[MAXPATHLEN];
extern caddr32_t user_stack;
extern uint32_t object_base;

static struct child_slot {
	struct pid id;
	struct plock lock;
	struct as space;
	proc_t process;
	klwp_t lwp;
	klwp_t *saved_lwp;
	k_sigset_t saved_mask;
	uint8_t saved_unpark;
	id_t saved_tid;
	uint32_t saved_stack, saved_base;
	char saved_path[MAXPATHLEN];
	int notify_parent;
} slots[BOOT_FORK_DEPTH];
unsigned boot_depth;
static pid_t last_pid = 1;

static void
activate(proc_t *p, klwp_t *active)
{
	kthread_t *t = curthread;
	t->t_procp = p;
	t->t_plockp = &p->p_lock;
	t->t_lwp = CPU->cpu_lwp = active;
	p->p_tlist = t;
}

__attribute__((export_name("fork32")))
int
fork32(int op, unsigned flags)
{
	proc_t *parent = curproc;
	if (op != 0 && op != 1)
		return -ENOTSUP;
	if (flags & ~(FORK_NOSIGCHLD | FORK_WAITPID))
		return -EINVAL;
	if (boot_depth == BOOT_FORK_DEPTH || parent->p_child || last_pid >= 32767)
		return -EAGAIN;
	struct child_slot *slot = &slots[boot_depth];
	bzero(slot, sizeof (*slot));
	proc_t *p = &slot->process;
	slot->notify_parent = !(flags & FORK_NOSIGCHLD);
	slot->id.pid_id = ++last_pid;
	slot->id.pid_ref = 1;
	p->p_pidp = &slot->id;
	p->p_parent = parent;
	p->p_ppid = parent->p_pid;
	p->p_sessp = parent->p_sessp;
	p->p_pgidp = parent->p_pgidp;
	p->p_model = parent->p_model;
	p->p_cred = parent->p_cred;
	p->p_zone = parent->p_zone;
	p->p_lockp = &slot->lock;
	p->p_stat = SRUN;
	p->p_as = &slot->space;
	p->p_brkbase = parent->p_brkbase;
	p->p_brksize = parent->p_brksize;
	p->p_user = parent->p_user;
	p->p_siginfo = parent->p_siginfo;
	p->p_ignore = parent->p_ignore;
	p->p_flag = parent->p_flag & (SJCTL | SNOWAIT | SUGID);
	p->p_lwpcnt = p->p_lwprcnt = 1;
	p->p_lwpid = parent->p_lwpid;
	slot->saved_tid = curthread->t_tid;
	slot->lwp.lwp_thread = curthread;
	slot->lwp.lwp_procp = p;
	slot->saved_lwp = curthread->t_lwp;
	slot->saved_mask = curthread->t_hold;
	slot->saved_unpark = curthread->t_unpark;
	curthread->t_unpark = 0;
	bcopy(canonical, slot->saved_path, MAXPATHLEN);
	slot->saved_stack = user_stack;
	slot->saved_base = object_base;
	parent->p_child = p;
	parent->p_tlist = NULL;
	boot_ct_fork();
	fork_files(boot_depth++);
	activate(p, &slot->lwp);
	lwp_start();
	return p->p_pid;
}

__attribute__((export_name("finishChild")))
void
finish_child(int code)
{
	proc_t *p = curproc;
	if (!boot_depth)
		__builtin_trap();
	boot_doors_exit();
	boot_ct_exit();
	struct child_slot *slot = &slots[--boot_depth];
	if (p != &slot->process || !slot->saved_lwp)
		__builtin_trap();
	restore_files(boot_depth);
	bcopy(slot->saved_path, canonical, MAXPATHLEN);
	user_stack = slot->saved_stack;
	object_base = slot->saved_base;
	curthread->t_hold = slot->saved_mask;
	curthread->t_unpark = slot->saved_unpark;
	curthread->t_tid = slot->saved_tid;
	activate(p->p_parent, slot->saved_lwp);
	slot->saved_lwp = NULL;
	p->p_tlist = NULL;
	p->p_stat = SZOMB;
	p->p_wdata = code & 255;
	p->p_wcode = CLD_EXITED;
	if (code < 0 || (curproc->p_flag & SNOWAIT) ||
	    PTOU(curproc)->u_signal[SIGCLD - 1] == SIG_IGN)
		curproc->p_child = NULL;
	else if (slot->notify_parent)
		sigaddset(&curproc->p_sig, SIGCLD);
}

__attribute__((export_name("wait32")))
int
wait32(int type, int pid, uint32_t addr, int flags)
{
	proc_t *p = curproc->p_child;
	if ((flags & ~WOPTMASK) || !(flags & WEXITED))
		return -EINVAL;
	if (!p || p->p_stat != SZOMB || !(type == P_ALL ||
	    (type == P_PID && pid == p->p_pid) || (type == P_PGID && pid == p->p_pgrp)))
		return -ECHILD;
	siginfo32_t info;
	bzero(&info, sizeof (info));
	info.si_signo = SIGCLD;
	info.si_code = CLD_EXITED;
	info.si_pid = p->p_pid;
	info.si_status = p->p_wdata;
	if (copyout(&info, (void *)(uintptr_t)addr, sizeof (info)))
		return -EFAULT;
	if (!(flags & WNOWAIT)) {
		curproc->p_child = NULL;
		sigdelset(&curproc->p_sig, SIGCLD);
	}
	return 0;
}

extern void commit_image(void), exec_files(void);

__attribute__((export_name("commitExec")))
void
commit_exec(void)
{
	proc_t *p = curproc;
	p->p_flag |= SEXECED;
	boot_doors_exit();
	boot_ct_exec();
	lwp_reset();
	commit_image();
	exec_files();
	p->p_brkbase = NULL;
	p->p_brksize = 0;
	user_stack = 0;
	object_base = 0x60000000;
	mutex_enter(&p->p_lock);
	for (int sig = 1; sig < NSIG; sig++) {
		void (*handler)() = PTOU(p)->u_signal[sig - 1];
		if (handler != SIG_DFL && handler != SIG_IGN)
			setsigact(sig, SIG_DFL, &nullsmask, 0);
	}
	mutex_exit(&p->p_lock);
}

/* Only the current process and its single child are addressable. */
int
group_call(int op, pid_t pid, pid_t pgid)
{
	static sess_t session[BOOT_FORK_DEPTH + 1];
	proc_t *p = curproc;
	if (op == -1) { /* kill(pid, 0) */
		if (pid == 0 || pid == -1 || pid == p->p_pid || pid == -p->p_pgrp)
			return 0;
		p = p->p_child;
		return p && (pid == p->p_pid || pid == -p->p_pgrp) ? 0 : -ESRCH;
	}
	if (op == PGRPSYS_GETPGRP)
		return p->p_pgrp;
	if (op == PGRPSYS_SETPGRP || op == PGRPSYS_SETSID) {
		if (p->p_pid == p->p_pgrp)
			return op == PGRPSYS_SETSID ? -EPERM : p->p_sessp->s_sid;
		session[boot_depth].s_sidp = p->p_pgidp = p->p_pidp;
		p->p_sessp = &session[boot_depth];
		return p->p_pid;
	}
	if (pid && pid != p->p_pid) {
		p = p->p_child;
		if (!p || pid != p->p_pid)
			return -ESRCH;
	}
	if (op == PGRPSYS_GETSID)
		return p->p_sessp->s_sid;
	if (op == PGRPSYS_GETPGID)
		return p->p_pgrp;
	if (op != PGRPSYS_SETPGID || pgid < 0)
		return -EINVAL;
	if (p != curproc && (p->p_flag & SEXECED))
		return -EACCES;
	if (p->p_sessp->s_sid == p->p_pid || p->p_sessp != curproc->p_sessp)
		return -EPERM;
	if (!pgid || pgid == p->p_pid)
		p->p_pgidp = p->p_pidp;
	else if (pgid != p->p_pgrp)
		return -EPERM;
	return 0;
}
