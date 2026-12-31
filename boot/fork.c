/* Run a single fork child before resuming the parent. The worker owns one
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

extern void fork_files(void), restore_files(void);
extern char canonical[MAXPATHLEN];
static char saved_path[MAXPATHLEN];
extern caddr32_t user_stack;
extern uint32_t object_base;
static struct pid id;
static struct plock lock;
static struct as space;
static proc_t offspring;
static klwp_t lwp;
static klwp_t *saved_lwp;
static k_sigset_t saved_mask;
static uint8_t saved_unpark;
static uint32_t saved_stack, saved_base;
static int status, notify_parent;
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
	proc_t *parent = curproc, *p = &offspring;
	if (op != 0 && op != 1)
		return -ENOTSUP;
	if (flags & ~(FORK_NOSIGCHLD | FORK_WAITPID))
		return -EINVAL;
	if (parent == p || parent->p_child || last_pid >= 32767)
		return -EAGAIN;
	bzero(p, sizeof (*p));
	bzero(&lwp, sizeof (lwp));
	notify_parent = !(flags & FORK_NOSIGCHLD);
	id.pid_id = ++last_pid;
	id.pid_ref = 1;
	p->p_pidp = &id;
	p->p_parent = parent;
	p->p_ppid = parent->p_pid;
	p->p_sessp = parent->p_sessp;
	p->p_pgidp = parent->p_pgidp;
	p->p_model = parent->p_model;
	p->p_cred = parent->p_cred;
	p->p_zone = parent->p_zone;
	p->p_lockp = &lock;
	p->p_stat = SRUN;
	p->p_as = &space;
	p->p_brkbase = parent->p_brkbase;
	p->p_brksize = parent->p_brksize;
	p->p_user = parent->p_user;
	p->p_siginfo = parent->p_siginfo;
	p->p_ignore = parent->p_ignore;
	p->p_flag = parent->p_flag & (SJCTL | SNOWAIT | SUGID);
	p->p_lwpcnt = p->p_lwprcnt = p->p_lwpid = 1;
	lwp.lwp_thread = curthread;
	lwp.lwp_procp = p;
	saved_lwp = curthread->t_lwp;
	saved_mask = curthread->t_hold;
	saved_unpark = curthread->t_unpark;
	curthread->t_unpark = 0;
	bcopy(canonical, saved_path, MAXPATHLEN);
	saved_stack = user_stack;
	saved_base = object_base;
	parent->p_child = p;
	parent->p_tlist = NULL;
	fork_files();
	activate(p, &lwp);
	return p->p_pid;
}

__attribute__((export_name("finishChild")))
void
finish_child(int code)
{
	proc_t *p = curproc;
	if (p != &offspring || !saved_lwp)
		__builtin_trap();
	restore_files();
	bcopy(saved_path, canonical, MAXPATHLEN);
	user_stack = saved_stack;
	object_base = saved_base;
	curthread->t_hold = saved_mask;
	curthread->t_unpark = saved_unpark;
	activate(p->p_parent, saved_lwp);
	saved_lwp = NULL;
	p->p_tlist = NULL;
	p->p_stat = SZOMB;
	status = code & 255;
	if (code < 0 || (curproc->p_flag & SNOWAIT) ||
	    PTOU(curproc)->u_signal[SIGCLD - 1] == SIG_IGN)
		curproc->p_child = NULL;
	else if (notify_parent)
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
	info.si_status = status;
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
	static sess_t session;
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
		session.s_sidp = p->p_pgidp = p->p_pidp;
		p->p_sessp = &session;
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
