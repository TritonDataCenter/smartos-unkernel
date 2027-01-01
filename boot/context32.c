/* The single initial LWP has a fixed user stack. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/synch.h>
#include <sys/synch32.h>
#include "host.h"

__attribute__((import_module("user"), import_name("reg32")))
extern uint32_t reg32(unsigned);
__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);

caddr32_t user_stack;

__attribute__((export_name("stackLimit")))
int
stack_limit(uint32_t addr, uint32_t bytes)
{
	struct rlimit32 rl = { bytes, bytes };
	return -copyout(&rl, (void *)(uintptr_t)addr, sizeof (rl));
}

__attribute__((export_name("fileLimit")))
int
file_limit(uint32_t addr)
{
	return stack_limit(addr, BOOT_NFDS);
}

__attribute__((export_name("wideLimit")))
int
wide_limit(int which, uint32_t addr, uint32_t stack)
{
	uint64_t limit;
	switch (which) {
	case RLIMIT_STACK: limit = stack; break;
	case RLIMIT_NOFILE: limit = BOOT_NFDS; break;
	case RLIMIT_CORE: limit = 0; break;
	default: return -ENOTSUP;
	}
	uint64_t pair[2] = { limit, limit };
	return -copyout(pair, (void *)(uintptr_t)addr, sizeof (pair));
}

/* The bootstrap worker has a fixed-size descriptor table. */
__attribute__((export_name("setFileLimit")))
int
set_file_limit(uint32_t addr)
{
	struct rlimit32 rl;
	if (copyin((void *)(uintptr_t)addr, &rl, sizeof (rl)))
		return -EFAULT;
	if (rl.rlim_cur > rl.rlim_max)
		return -EINVAL;
	if (rl.rlim_max > BOOT_NFDS)
		return -EPERM;
	return rl.rlim_cur == BOOT_NFDS ? 0 : -ENOTSUP;
}

static void
snapshot(ucontext32_t *uc, uint32_t bottom, uint32_t top)
{
	bzero(uc, sizeof (*uc));
	uc->uc_flags = UC_SIGMASK | UC_STACK | UC_CPU;
	sigktou(&curthread->t_hold, &uc->uc_sigmask);
	uc->uc_stack.ss_sp = bottom;
	uc->uc_stack.ss_size = top - bottom;
	for (int i = 0; i < _NGREG32; i++)
		uc->uc_mcontext.gregs[i] = reg32(i);
}

/* Native libc gets the initial stack bounds from getcontext before
 * registering its per-thread stack_t. Only advertise fields we supply. */
__attribute__((export_name("context64")))
int
context64(int cmd, uint32_t addr, uint32_t bottom, uint32_t top)
{
	void *dst = (void *)(uintptr_t)addr;
	switch (cmd) {
	case GETCONTEXT: {
		ucontext_t uc = { 0 };
		uc.uc_flags = UC_SIGMASK | UC_STACK;
		sigktou(&curthread->t_hold, &uc.uc_sigmask);
		uc.uc_stack.ss_sp = (void *)(uintptr_t)bottom;
		uc.uc_stack.ss_size = top - bottom;
		return -copyout(&uc, dst, sizeof (uc));
	}
	case GETUSTACK: {
		uint64_t ptr = user_stack;
		return -copyout(&ptr, dst, sizeof (ptr));
	}
	case SETUSTACK: {
		stack_t stk;
		if (copyin(dst, &stk, sizeof (stk)))
			return -EFAULT;
		user_stack = addr;
		return 0;
	}
	default:
		return -ENOTSUP;
	}
}

__attribute__((export_name("context32")))
int
context32(int cmd, uint32_t addr, uint32_t bottom, uint32_t top)
{
	void *dst = (void *)(uintptr_t)addr;
	switch (cmd) {
	case GETCONTEXT: {
		ucontext32_t uc;
		snapshot(&uc, bottom, top);
		uc.uc_mcontext.gregs[EAX] = 0;
		uc.uc_mcontext.gregs[EFL] &= ~1;
		return -copyout(&uc, dst, sizeof (uc));
	}
	case GETUSTACK:
		return -copyout(&user_stack, dst, sizeof (user_stack));
	case SETUSTACK:
		if (addr > UINT32_MAX - sizeof (stack32_t) + 1)
			return -EFAULT;
		for (int i = 0; i < sizeof (stack32_t); ++i)
			if (load8(addr + i) < 0)
				return -EFAULT;
		user_stack = addr;
		return 0;
	default:
		return -ENOTSUP;
	}
}

/* A private condition variable cannot have a different sleeping LWP in
 * this process. Keep the kernel waiter hint coherent as in lwp_sobj.c. */
__attribute__((export_name("broadcast")))
int
broadcast(uint32_t addr)
{
	lwp_cond_t *cv = (lwp_cond_t *)(uintptr_t)addr;
	if (addr > UINT32_MAX - sizeof (*cv) + 1)
		return -EFAULT;
	uintptr_t p = (uintptr_t)&cv->cond_type;
	int lo = load8(p), hi = load8(p + 1);
	if (lo < 0 || hi < 0 || subyte((void *)p, lo) ||
	    subyte((void *)(p + 1), hi))
		return -EFAULT;
	if (lo || hi)
		return -ENOTSUP;
	return subyte(&cv->cond_waiters_kernel, 0) ? -EFAULT : 0;
}

/* Match the i386 sendsig32 frame. Deliver a pending child exit or
 * timer interrupt at a blocking call. The old PC resumes with EINTR. */
struct child_frame {
	uint32_t retaddr, signo, sip, ucp;
	ucontext32_t uc;
	siginfo32_t info;
};
static int delivering[BOOT_CHILDREN + 1];

void
reset_delivery(void)
{
	delivering[boot_slot] = 0;
}

/* Last word tells kwemu whether a signal interrupted the registers.
 * Ordinary libc siglongjmp must preserve this LWP's active TLS state. */
static greg32_t restored[_NGREG32 + 1];
extern int wait32(int, int, uint32_t, int);

uint64_t
deliver_signal(int signo, uint32_t mask, uint32_t bottom, uint32_t top)
{
	proc_t *p = curproc;
	sigset_t user;
	k_sigset_t temporary;
	struct child_frame frame;
	uintptr_t handler = (uintptr_t)PTOU(p)->u_signal[signo - 1];
	if (delivering[boot_slot] || handler <= 1)
		return 0;
	/* A blocked event port keeps the current LWP mask. Only
	 * sigsuspend supplies a replacement mask. */
	if (mask) {
		if (copyin((void *)(uintptr_t)mask, &user, sizeof (user)))
			return 0;
		sigutok(&user, &temporary);
	} else {
		temporary = curthread->t_hold;
	}
	if (sigismember(&temporary, signo))
		return 0;
	uint32_t sp = reg32(UESP);
	if (sp > top || sp < bottom + sizeof (frame) + 16)
		return 0;
	sp = ((sp - sizeof (frame)) & ~15U) - 4;
	struct child_frame *dst = (void *)(uintptr_t)sp;
	bzero(&frame, sizeof (frame));
	frame.retaddr = UINT32_MAX;
	frame.signo = signo;
	frame.ucp = (uintptr_t)&dst->uc;
	frame.sip = (uintptr_t)&dst->info;
	ucontext32_t *uc = &frame.uc;
	snapshot(uc, bottom, top);
	uc->uc_mcontext.gregs[EAX] = EINTR;
	uc->uc_mcontext.gregs[EFL] |= 1;
	if (signo == SIGALRM) {
		frame.info.si_signo = signo;
		frame.info.si_code = SI_TIMER;
	}
	if (copyout(&frame, dst, sizeof (frame)) ||
	    (signo == SIGCLD && wait32(P_ALL, 0, frame.sip, WEXITED | WNOWAIT)))
		return 0;
	if (signo == SIGCLD)
		sigdelset(&p->p_sig, signo);
	sigorset(&temporary, &PTOU(p)->u_sigmask[signo - 1]);
	if (!sigismember(&PTOU(p)->u_signodefer, signo))
		sigaddset(&temporary, signo);
	curthread->t_hold = temporary;
	delivering[boot_slot] = 1;
	return ((uint64_t)sp << 32) | handler;
}

__attribute__((export_name("deliverChild")))
uint64_t
deliver_child(uint32_t mask, uint32_t bottom, uint32_t top)
{
	if (!sigismember(&curproc->p_sig, SIGCLD) || !curproc->p_child)
		return 0;
	return deliver_signal(SIGCLD, mask, bottom, top);
}

__attribute__((export_name("restoreContext32")))
intptr_t
restore_context32(uint32_t addr)
{
	ucontext32_t uc;
	/* sigjmp_buf need only supply the integer part of the context. */
	if (copyin((void *)(uintptr_t)addr, &uc, __builtin_offsetof(ucontext32_t, uc_mcontext.fpregs)))
		return -EFAULT;
	if (!(uc.uc_flags & UC_CPU) || (uc.uc_flags & ~(UC_CPU | UC_SIGMASK | UC_STACK)))
		return -ENOTSUP;
	if ((uc.uc_flags & UC_STACK) && user_stack)
		(void) copyout(&uc.uc_stack, (void *)(uintptr_t)user_stack, sizeof (uc.uc_stack));
	bcopy(uc.uc_mcontext.gregs, restored, sizeof (uc.uc_mcontext.gregs));
	restored[_NGREG32] = delivering[boot_slot];
	if (uc.uc_flags & UC_SIGMASK)
		sigutok(&uc.uc_sigmask, &curthread->t_hold);
	delivering[boot_slot] = 0;
	return (uintptr_t)restored;
}
