/* Start a fork child before resuming the parent. The worker owns one
 * active LWP at a time. Address spaces are separate kwemu instances. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/cpuvar.h>
#include <sys/errno.h>
#include <sys/fork.h>
#include <sys/session.h>
#include <sys/pgrpsys.h>
#include <sys/wait.h>
#include <sys/poll.h>
#include "devpoll.h"
#include "pipe.h"
#include "ports.h"
#include <vm/as.h>

#include "host.h"
#include "console.h"
#include "procfs.h"
#include <sys/msacct.h>
#include "volume.h"
#include "zpl.h"
extern void boot_copy_cred(proc_t *, unsigned);
#include "contracts.h"
#include "doors.h"
extern void save_files(unsigned), restore_files(unsigned);
extern void fork_files(void), exit_files(void);
extern char canonical[MAXPATHLEN];
extern caddr32_t user_stack;
extern uint32_t object_base;

enum { PARK_DOOR = 1, PARK_FIFO, PARK_ALARM, PARK_POLL, PARK_SUPERVISOR };

static struct child_slot {
	struct pid id, group;
	struct plock lock;
	struct as space;
	proc_t process;
	klwp_t lwp;
	unsigned parent, terminal;
	int parked, notify_parent, yielded, niceness, shell, detached;
	unsigned completion;
	struct pipe_end *fifo;
	struct devpoll *listener;
	uint64_t file_sequence;
	k_sigset_t saved_mask;
	short poll_events;
} slots[BOOT_CHILDREN + 1];

static struct activation {
	proc_t *proc;
	klwp_t *lwp;
	k_sigset_t mask;
	uint8_t unpark;
	id_t tid;
	uint32_t stack, base;
	char path[MAXPATHLEN], cwd[MAXPATHLEN];
} suspended[BOOT_CHILDREN + 1];
unsigned boot_slot;
unsigned boot_child_limit = BOOT_SHELL_CHILDREN;

/* Resident service processes use up the interactive fork budget.
 * Reserve twelve more slots for the init worker's service descendants. */
__attribute__((export_name("initServices")))
void
init_services(void)
{
	if (!boot_slot && curproc->p_pid == 1)
		boot_child_limit = BOOT_CHILDREN;
}
static pid_t last_pid = 1;

/* The initial process has no child_slot. A suspended process has no
 * p_tlist while the CPU belongs to its child or a door server. */
proc_t *
boot_proc(unsigned index, hrtime_t *time)
{
	if (index > BOOT_CHILDREN)
		return NULL;
	proc_t *p = index == boot_slot ? curproc :
	    index ? &slots[index].process : suspended[0].proc;
	if (!p || !p->p_stat)
		return NULL;
	if (time) {
		klwp_t *lwp = index == boot_slot ? curthread->t_lwp :
		    index ? &slots[index].lwp : suspended[0].lwp;
		*time = lwp->lwp_mstate.ms_acct[LMS_USER];
	}
	return p;
}

int
zpl_cwd_busy(const char *mount)
{
	if (zpl_within(boot_cwd, mount))
		return 1;
	for (unsigned i = 0; i <= BOOT_CHILDREN; i++) {
		proc_t *p = boot_proc(i, NULL);
		if (p && p->p_stat != SZOMB && suspended[i].lwp && zpl_within(suspended[i].cwd, mount))
			return 1;
	}
	return 0;
}

static void
activate(proc_t *p, klwp_t *active)
{
	kthread_t *t = curthread;
	t->t_procp = p;
	t->t_cred = p->p_cred;
	t->t_plockp = &p->p_lock;
	t->t_lwp = CPU->cpu_lwp = active;
	p->p_tlist = t;
}

static void
save_current(void)
{
	struct activation *s = &suspended[boot_slot];
	s->proc = curproc;
	s->lwp = curthread->t_lwp;
	s->mask = curthread->t_hold;
	s->unpark = curthread->t_unpark;
	s->tid = curthread->t_tid;
	s->stack = user_stack;
	s->base = object_base;
	bcopy(canonical, s->path, MAXPATHLEN);
	bcopy(boot_cwd, s->cwd, MAXPATHLEN);
	save_files(boot_slot);
	curproc->p_tlist = NULL;
}

static void
resume_process(unsigned index)
{
	struct activation *s = &suspended[index];
	if (!s->lwp)
		__builtin_trap();
	boot_slot = index;
	restore_files(index);
	bcopy(s->path, canonical, MAXPATHLEN);
	bcopy(s->cwd, boot_cwd, MAXPATHLEN);
	user_stack = s->stack;
	object_base = s->base;
	curthread->t_hold = s->mask;
	curthread->t_unpark = s->unpark;
	curthread->t_tid = s->tid;
	activate(s->proc, s->lwp);
	s->lwp = NULL;
}

/* This worker supports lowering the process priority. The dispatcher
 * gives a niced process shorter turns at the virtual CPU. */
__attribute__((export_name("adjustNice")))
int
adjust_nice(int delta)
{
	if (delta < 0)
		return -EPERM;
	int *value = &slots[boot_slot].niceness;
	*value += MIN(delta, NZERO - 1 - *value);
	return *value;
}

static struct child_slot *
process_slot(proc_t *p)
{
	for (unsigned i = 1; i <= BOOT_CHILDREN; i++)
		if (p == &slots[i].process)
			return &slots[i];
	return &slots[0];
}

unsigned
boot_terminal(void)
{
	return slots[boot_slot].terminal;
}

unsigned
terminal_device(proc_t *p)
{
	unsigned index = process_slot(p)->terminal;
	return TERMINAL_DEV(index);
}

int
boot_nice(proc_t *p)
{
	return process_slot(p)->niceness;
}

/* Only a yielded shell child can be resumed by its direct parent.
 * Door servers keep their separate, synchronous dispatch protocol. */
static int
yielded(proc_t *p)
{
	return process_slot(p)->yielded;
}

__attribute__((export_name("yieldChild")))
int
yield_child(void)
{
	struct child_slot *slot = &slots[boot_slot];
	if (!boot_slot || slot->parked || !suspended[slot->parent].lwp)
		return -EINVAL;
	slot->yielded = 1;
	save_current();
	resume_process(slot->parent);
	return 0;
}

static unsigned
yielded_slot(pid_t pid, int descendants)
{
	for (unsigned i = 1; i <= BOOT_CHILDREN; i++) {
		struct child_slot *slot = &slots[i];
		if (!slot->yielded || slot->id.pid_id != pid || !suspended[i].lwp)
			continue;
		/* ksh forks pipeline producers from the group leader. A group
		 * stop reaches descendants, but never crosses terminal owners. */
		while (slot->parent != boot_slot) {
			if (!descendants || !slot->parent)
				return 0;
			slot = &slots[slot->parent];
			if (slot->shell)
				return 0;
		}
		return i;
	}
	return 0;
}

__attribute__((export_name("resumeChild")))
int
resume_child(pid_t pid)
{
	unsigned index = yielded_slot(pid, 0);
	if (!index)
		return -ECHILD;
	slots[index].yielded = 0;
	save_current();
	resume_process(index);
	return 0;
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
	unsigned index = 1;
	for (; index <= boot_child_limit; index++) {
		proc_t *child = &slots[index].process;
		if (!child->p_stat)
			break;
	}
	if (index > boot_child_limit || last_pid >= 32767 ||
	    (parent->p_child && parent->p_child->p_stat != SZOMB &&
	    !yielded(parent->p_child) &&
	    process_slot(parent->p_child)->parked != PARK_DOOR &&
	    process_slot(parent->p_child)->parked != PARK_POLL &&
	    process_slot(parent->p_child)->parked != PARK_SUPERVISOR))
		return -EAGAIN;
	struct child_slot *slot = &slots[index];
	bzero(slot, sizeof (*slot));
	proc_t *p = &slot->process;
	slot->notify_parent = !(flags & FORK_NOSIGCHLD);
	slot->niceness = slots[boot_slot].niceness;
	slot->terminal = boot_terminal();
	slot->id.pid_id = ++last_pid;
	slot->id.pid_ref = 1;
	p->p_pidp = &slot->id;
	p->p_parent = parent;
	p->p_ppid = parent->p_pid;
	p->p_sessp = parent->p_sessp;
	/* Keep the group number stable after a sibling leader is reaped. */
	slot->group.pid_id = parent->p_pgrp;
	p->p_pgidp = &slot->group;
	p->p_model = parent->p_model;
	boot_copy_cred(p, index);
	p->p_secflags = parent->p_secflags;
	p->p_zone = parent->p_zone;
	p->p_lockp = &slot->lock;
	p->p_stat = SRUN;
	p->p_as = &slot->space;
	p->p_brkbase = parent->p_brkbase;
	p->p_brksize = parent->p_brksize;
	p->p_user = parent->p_user;
	PTOU(p)->u_start.tv_sec = gethrestime_sec();
	p->p_siginfo = parent->p_siginfo;
	p->p_ignore = parent->p_ignore;
	p->p_flag = parent->p_flag & (SJCTL | SNOWAIT | SUGID);
	p->p_lwpcnt = p->p_lwprcnt = 1;
	p->p_lwpid = parent->p_lwpid;
	slot->parent = boot_slot;
	slot->lwp.lwp_thread = curthread;
	slot->lwp.lwp_procp = p;
	slot->lwp.lwp_sigaltstack = curthread->t_lwp->lwp_sigaltstack;
	p->p_sibling = parent->p_child;
	if (p->p_sibling)
		p->p_sibling->p_psibling = p;
	parent->p_child = p;
	boot_ct_fork(index);
	save_current();
	fork_files();
	boot_slot = index;
	curthread->t_unpark = 0;
	activate(p, &slot->lwp);
	lwp_start();
	return p->p_pid;
}

/* A server can wait for clients without losing its LWP or file table.
 * Its launcher receives the ordinary parent return value from fork1. */
__attribute__((export_name("parkServer")))
int
park_server(void)
{
	struct child_slot *slot = &slots[boot_slot];
	if (!boot_slot || slot->parked || !suspended[slot->parent].lwp)
		return -EINVAL;
	slot->parked = PARK_DOOR;
	save_current();
	resume_process(slot->parent);
	return 0;
}

/* A daemon can wait for FIFO activity after its launcher exits. The
 * masked poll holds the open descriptor and old mask until resumption. */
extern int poll_files(uint32_t, unsigned, int);

static int
fifo_interrupted(proc_t *p, k_sigset_t mask)
{
	k_sigset_t pending = p->p_sig;
	sigdiffset(&pending, &mask);
	sigdiffset(&pending, &p->p_ignore);
	return !sigisempty(&pending);
}

static int
can_park(struct child_slot *slot)
{
	return boot_slot && !slot->parked && suspended[slot->parent].lwp &&
	    curproc->p_lwpcnt == 1 && curproc->p_sessp->s_sid == curproc->p_pid;
}

int
can_pause_alarm(void)
{
	return can_park(&slots[boot_slot]);
}

/* A detached single-threaded daemon can pause until its one-shot alarm.
 * Its launcher must be free to return to the service restarter meanwhile. */
extern hrtime_t real_deadline(void);

__attribute__((export_name("parkAlarm")))
hrtime_t
park_alarm(void)
{
	struct child_slot *slot = &slots[boot_slot];
	hrtime_t deadline = real_deadline();
	if (!deadline || !can_pause_alarm())
		return 0;
	slot->parked = PARK_ALARM;
	save_current();
	resume_process(slot->parent);
	return deadline;
}

__attribute__((export_name("parkFifo")))
int
park_fifo(uint32_t addr, uint32_t sigmask, int nowait)
{
	struct child_slot *slot = &slots[boot_slot];
	struct pollfd p;
	sigset_t mask;
	if (copyin((void *)(uintptr_t)addr, &p, sizeof (p)) ||
	    copyin((void *)(uintptr_t)sigmask, &mask, sizeof (mask)))
		return -EFAULT;
	k_sigset_t temporary;
	sigutok(&mask, &temporary);
	if (fifo_interrupted(curproc, temporary))
		return -EINTR;
	int ready = poll_files(addr, 1, 1);
	if (ready || nowait)
		return ready;
	/* Only a detached session leader can outlive its launcher. */
	if (!can_park(slot))
		return -ENOTSUP;
	if (!(slot->fifo = fd_pipe(p.fd)))
		return -EBADF;
	slot->saved_mask = curthread->t_hold;
	curthread->t_hold = temporary;
	slot->poll_events = p.events | POLLERR | POLLHUP;
	slot->parked = PARK_FIFO;
	save_current();
	resume_process(slot->parent);
	return -EAGAIN; /* Retry this poll after the worker wakes the daemon. */
}

static unsigned
wait_slot(pid_t pid, int kind)
{
	for (unsigned i = 1; i <= BOOT_CHILDREN; i++)
		if (slots[i].parked == kind && slots[i].id.pid_id == pid)
			return i;
	return 0;
}

__attribute__((export_name("fifoReady")))
int
fifo_ready(pid_t pid)
{
	unsigned i = wait_slot(pid, PARK_FIFO);
	return i && ((pipe_ready(slots[i].fifo) & slots[i].poll_events) ||
	    fifo_interrupted(&slots[i].process, suspended[i].mask));
}

static struct child_slot *
resume_waiter(pid_t pid, int kind)
{
	unsigned i = wait_slot(pid, kind);
	if (!i)
		__builtin_trap();
	struct child_slot *slot = &slots[i];
	slot->parent = boot_slot;
	slot->parked = 0;
	slot->fifo = NULL;
	save_current();
	resume_process(i);
	return slot;
}

/* Preserve an idle listener while its launcher returns. Poll readiness
 * without copying results into another process's address space. */
__attribute__((export_name("parkListener")))
int
park_listener(unsigned fd)
{
	struct child_slot *slot = &slots[boot_slot];
	struct devpoll *p = fd == UINT32_MAX ? sleeping_listener() : fd_devpoll(fd);
	if (!boot_slot || slot->parked || !suspended[slot->parent].lwp ||
	    !p || (fd != UINT32_MAX && !devpoll_socket(p, 0)))
		return -EINVAL;
	slot->listener = p;
	slot->file_sequence = port_file_sequence();
	slot->parked = PARK_POLL;
	save_current();
	resume_process(slot->parent);
	return 0;
}

__attribute__((export_name("listenerReady")))
int
listener_ready(pid_t pid)
{
	unsigned i = wait_slot(pid, PARK_POLL);
	return i && (slots[i].file_sequence != port_file_sequence() ||
	    devpoll_ready(slots[i].listener));
}

__attribute__((export_name("resumeListener")))
void
resume_listener(pid_t pid)
{
	(void) resume_waiter(pid, PARK_POLL);
}

/* ctrun waits for its one service child. Keep that wait intact until
 * the service exits, even after the SMF method itself has returned. */
__attribute__((export_name("parkSupervisor")))
int
park_supervisor(int type, int pid, uint32_t addr, int flags)
{
	struct child_slot *slot = &slots[boot_slot];
	proc_t *p = curproc->p_child;
	if (!boot_slot || slot->parked || !suspended[slot->parent].lwp ||
	    !p || p->p_sibling || process_slot(p)->parked != PARK_POLL ||
	    (flags & WNOHANG) || !(flags & WEXITED) || (flags & ~WOPTMASK) ||
	    !(type == P_ALL || (type == P_PID && pid == p->p_pid)))
		return -EINVAL;
	slot->parked = PARK_SUPERVISOR;
	save_current();
	resume_process(slot->parent);
	return 0;
}

__attribute__((export_name("supervisorReady")))
int
supervisor_ready(pid_t pid)
{
	unsigned i = wait_slot(pid, PARK_SUPERVISOR);
	proc_t *child = slots[i].process.p_child;
	return i && (!child || child->p_stat == SZOMB);
}

__attribute__((export_name("resumeSupervisor")))
void
resume_supervisor(pid_t pid)
{
	(void) resume_waiter(pid, PARK_SUPERVISOR);
}

__attribute__((export_name("resumeAlarm")))
void
resume_alarm(pid_t pid)
{
	(void) resume_waiter(pid, PARK_ALARM);
}

__attribute__((export_name("resumeFifo")))
int
resume_fifo(pid_t pid, uint32_t addr)
{
	struct child_slot *slot = resume_waiter(pid, PARK_FIFO);
	int pending = fifo_interrupted(curproc, curthread->t_hold);
	curthread->t_hold = slot->saved_mask;
	return pending ? -EINTR : poll_files(addr, 1, 1);
}

static void
finish(int code, int reason)
{
	proc_t *p = curproc;
	if (!boot_slot)
		__builtin_trap();
	boot_doors_exit();
	boot_ct_depart(code);
	boot_ct_exit();
	struct child_slot *slot = &slots[boot_slot];
	if (p != &slot->process)
		__builtin_trap();
	if (slot->shell) {
		extern void terminal_detach(void);
		terminal_detach();
		session_end();
	}
	exit_files();
	/* Multiple parked door subscribers can outlive their launcher.
	 * Reap completed siblings even if they precede a live server. */
	while (p->p_child) {
		if (p->p_child->p_stat != SRUN) {
			freeproc(p->p_child);
			continue;
		}
		proc_t *daemon = p->p_child;
		struct child_slot *child = process_slot(daemon);
		child->detached = child->parked && child->parked != PARK_DOOR;
		daemon->p_parent = suspended[0].proc;
		daemon->p_ppid = 1;
		p->p_child = daemon->p_sibling;
		daemon->p_sibling = NULL;
		if (p->p_child)
			p->p_child->p_psibling = NULL;
	}
	resume_process(slot->parent);
	p->p_tlist = NULL;
	if (slot->detached) {
		p->p_stat = 0;
		return;
	}
	static unsigned completion;
	slot->completion = ++completion;
	p->p_stat = SZOMB;
	p->p_wdata = code & 255;
	p->p_wcode = reason;
	if (code < 0 || (curproc->p_flag & SNOWAIT) ||
	    PTOU(curproc)->u_signal[SIGCLD - 1] == SIG_IGN)
		freeproc(p);
	else if (slot->notify_parent)
		sigaddset(&curproc->p_sig, SIGCLD);
}

__attribute__((export_name("finishChild")))
void
finish_child(int code)
{
	finish(code, CLD_EXITED);
}

/* Stopped jobs keep their saved user context, descriptors and timer.
 * They can still be selected explicitly for forced exit and cleanup. */
__attribute__((export_name("childStopped")))
int
child_stopped(pid_t pid)
{
	unsigned index = yielded_slot(pid, 0);
	return index && slots[index].process.p_stat == SSTOP;
}

static int
job_control(struct child_slot *slot, int sig)
{
	proc_t *p = &slot->process;
	int stop = sig != SIGCONT;
	if (stop == (p->p_stat == SSTOP))
		return 0;
	p->p_stat = stop ? SSTOP : SRUN;
	p->p_wcode = stop ? CLD_STOPPED : CLD_CONTINUED;
	p->p_wdata = sig;
	proc_t *parent = p->p_parent;
	if (slot->notify_parent && (parent->p_flag & SJCTL) &&
	    PTOU(parent)->u_signal[SIGCLD - 1] != SIG_IGN)
		sigaddset(&parent->p_sig, SIGCLD);
	return 0;
}

/* A positive result is the fatal signal number or a request to enter
 * the guest handler after switching contexts. */
#define CHILD_CAUGHT 128
__attribute__((export_name("childSignal")))
int
child_signal(pid_t pid, int sig, pid_t group)
{
	if (sig <= 0 || sig >= NSIG)
		return -EINVAL;
	int stop = sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU;
	int descendants = group && (stop || sig == SIGSTOP || sig == SIGCONT);
	unsigned index = yielded_slot(pid, descendants);
	if (!index || slots[index].shell)
		return -ESRCH;
	proc_t *p = &slots[index].process;
	if (group && (p->p_pgrp != group || p->p_sessp != curproc->p_sessp))
		return -ESRCH;
	if (sig == SIGKILL)
		return sig;
	if (sig == SIGSTOP || sig == SIGCONT) {
		job_control(&slots[index], sig);
		if (sig == SIGCONT && slots[index].parent == boot_slot) {
			if (sigismember(&p->p_sig, SIGHUP))
				return SIGHUP;
			if (sigismember(&p->p_sig, SIGINT))
				return SIGINT;
			if (sigismember(&p->p_sig, SIGTERM))
				return SIGTERM;
		}
		return 0;
	}
	if (!stop && sig != SIGTERM && sig != SIGINT && sig != SIGHUP &&
	    sig != SIGUSR1 && sig != SIGUSR2)
		return -ENOTSUP;
	void (*handler)() = PTOU(p)->u_signal[sig - 1];
	if (handler == SIG_IGN)
		return 0;
	if (sigismember(&suspended[index].mask, sig))
		return -ENOTSUP;
	if (handler != SIG_DFL) {
		/* The worker can install a signal frame by briefly restoring
		 * a suspended direct child before the next scheduling turn. */
		if (p->p_model == DATAMODEL_LP64 && p->p_lwpcnt == 1 &&
		    slots[index].parent == boot_slot && p->p_stat == SRUN)
			return CHILD_CAUGHT;
		return -ENOTSUP;
	}
	if (stop)
		return job_control(&slots[index], sig);
	if (p->p_stat == SSTOP) {
		sigaddset(&p->p_sig, sig);
		return 0;
	}
	return sig;
}

__attribute__((export_name("killChild")))
void
kill_child(int sig)
{
	finish(sig, CLD_KILLED);
}

__attribute__((export_name("wait32")))
int
wait32(int type, int pid, uint32_t addr, int flags)
{
	proc_t *p = curproc->p_child;
	if ((flags & ~WOPTMASK) || !(flags & (WEXITED | WSTOPPED | WCONTINUED | WTRAPPED)))
		return -EINVAL;
	int pending = 0;
	proc_t *first = NULL;
	for (; p; p = p->p_sibling) {
		/* Browser-owned shell sessions are reaped by their host only. */
		if (process_slot(p)->shell)
			continue;
		if (type != P_ALL && !(type == P_PID && pid == p->p_pid) &&
		    !(type == P_PGID && pid == p->p_pgrp))
			continue;
		if (p->p_stat == SZOMB) {
			/* A new foreground helper must not starve a finished
			 * background child from a shell's waitid(P_ALL). */
			if ((flags & WEXITED) && (!first || process_slot(p)->completion <
			    process_slot(first)->completion))
				first = p;
			continue;
		}
		if ((p->p_wcode == CLD_STOPPED && (flags & WSTOPPED)) ||
		    (p->p_wcode == CLD_CONTINUED && (flags & WCONTINUED)))
			break;
		pending |= yielded(p);
	}
	if (!p)
		p = first;
	if (!p && !pending)
		return -ECHILD;
	if (!p && !(flags & WNOHANG))
		return -EAGAIN;
	siginfo32_t info = {0};
	siginfo_t native = {0};
	if (p) {
		native.si_signo = info.si_signo = SIGCLD;
		native.si_code = info.si_code = p->p_wcode;
		native.si_pid = info.si_pid = p->p_pid;
		native.si_status = info.si_status = p->p_wdata;
	}
	void *out = (void *)(uintptr_t)addr;
	if (curproc->p_model == DATAMODEL_LP64 ?
	    copyout(&native, out, sizeof (native)) : copyout(&info, out, sizeof (info)))
		return -EFAULT;
	if (p && !(flags & WNOWAIT)) {
		if (p->p_stat != SZOMB) {
			p->p_wcode = p->p_wdata = 0;
			return 0;
		}
		/* Include already-reaped descendants once, as in exit.c. */
		curproc->p_cutime += NSEC_TO_TICK(p->p_acct[LMS_USER]) + p->p_cutime;
		curproc->p_cstime += NSEC_TO_TICK(p->p_acct[LMS_SYSTEM]) + p->p_cstime;
		freeproc(p);
	}
	return 0;
}

extern void commit_image(void), exec_files(void);

__attribute__((export_name("commitExec")))
void
commit_exec(unsigned bits, int reset_pipe)
{
	proc_t *p = curproc;
	p->p_model = bits == 64 ? DATAMODEL_LP64 : DATAMODEL_ILP32;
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
		if (handler != SIG_DFL && (handler != SIG_IGN || (reset_pipe && sig == SIGPIPE)))
			setsigact(sig, SIG_DFL, &nullsmask, 0);
	}
	mutex_exit(&p->p_lock);
}

/* A separate console for the local developer boot. PID 1 is suspended
 * and the repository server retains its own descriptors and VM. */
static int
start_shell(unsigned terminal)
{
	extern int prepare_shell(int), group_call(int, pid_t, pid_t);
	extern void console_init(void);
	if (boot_slot)
		return -EBUSY;
	if (terminal) {
		for (unsigned i = 1; i <= BOOT_CHILDREN; i++)
			if (slots[i].terminal == terminal && slots[i].process.p_stat)
				return -EBUSY;
	}
	int err = prepare_shell(0);
	if (err)
		return err;
	int pid = fork32(0, FORK_NOSIGCHLD);
	if (pid < 0)
		return pid;
	slots[boot_slot].terminal = terminal;
	slots[boot_slot].shell = terminal != 0;
	commit_exec(32, 0);
	exit_files();
	sigemptyset(&curthread->t_hold);
	if (group_call(PGRPSYS_SETSID, 0, 0) != pid)
		__builtin_trap();
	console_init();
	return pid;
}

__attribute__((export_name("diagnosticShell")))
int
diagnostic_shell(void)
{
	return start_shell(0);
}

__attribute__((export_name("openTerminal")))
int
open_terminal(unsigned index)
{
	if (!index || index >= BOOT_TERMINALS)
		return -EINVAL;
	return start_shell(index);
}

/* The current process and its direct children are addressable. */
int
group_call(int op, pid_t pid, pid_t pgid)
{
	static sess_t session[BOOT_CHILDREN + 1];
	proc_t *p = curproc;
	if (op == -1) { /* kill(pid, 0) */
		if (pid == 0 || pid == -1 || pid == p->p_pid || pid == -p->p_pgrp)
			return 0;
		for (p = p->p_child; p; p = p->p_sibling)
			if (pid == p->p_pid || pid == -p->p_pgrp)
				return 0;
		return -ESRCH;
	}
	if (op == PGRPSYS_GETPGRP)
		return p->p_pgrp;
	if (op == PGRPSYS_SETPGRP || op == PGRPSYS_SETSID) {
		if (p->p_pid == p->p_pgrp)
			return op == PGRPSYS_SETSID ? -EPERM : p->p_sessp->s_sid;
		session[boot_slot].s_sidp = p->p_pgidp = p->p_pidp;
		p->p_sessp = &session[boot_slot];
		return p->p_pid;
	}
	if (pid && pid != p->p_pid) {
		for (p = p->p_child; p && pid != p->p_pid; p = p->p_sibling)
			;
		if (!p)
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
	else if (pgid != p->p_pgrp) {
		unsigned i;
		for (i = 0; i <= BOOT_CHILDREN; i++) {
			proc_t *member = boot_proc(i, NULL);
			if (member && member->p_sessp == p->p_sessp &&
			    member->p_pgrp == pgid)
				break;
		}
		if (i > BOOT_CHILDREN)
			return -EPERM;
		struct child_slot *slot = process_slot(p);
		slot->group.pid_id = pgid;
		p->p_pgidp = &slot->group;
	}
	return 0;
}

/* A synchronous door invocation borrows the worker, independent of the
 * fork chain. The server's original launcher may have exited long ago. */
static int door_caller_slot = -1;

int
enter_server(pid_t pid)
{
	if (door_caller_slot >= 0)
		return -EBUSY;
	for (unsigned i = 1; i <= BOOT_CHILDREN; i++) {
		if (slots[i].parked != PARK_DOOR || slots[i].id.pid_id != pid || !suspended[i].lwp)
			continue;
		door_caller_slot = boot_slot;
		save_current();
		resume_process(i);
		return 0;
	}
	return -EAGAIN;
}

void
leave_server(void)
{
	if (door_caller_slot < 0 || !slots[boot_slot].parked)
		__builtin_trap();
	save_current();
	resume_process(door_caller_slot);
	door_caller_slot = -1;
}
