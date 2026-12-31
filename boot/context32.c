/* The single initial LWP has a fixed user stack. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/ucontext.h>
#include <sys/resource.h>
#include <sys/synch.h>
#include <sys/synch32.h>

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

__attribute__((export_name("context32")))
int
context32(int cmd, uint32_t addr, uint32_t bottom, uint32_t top)
{
	void *dst = (void *)(uintptr_t)addr;
	switch (cmd) {
	case GETCONTEXT: {
		ucontext32_t uc;
		bzero(&uc, sizeof (uc));
		uc.uc_flags = UC_SIGMASK | UC_STACK | UC_CPU;
		sigktou(&curthread->t_hold, &uc.uc_sigmask);
		uc.uc_stack.ss_sp = bottom;
		uc.uc_stack.ss_size = top - bottom;
		for (int i = 0; i < _NGREG32; i++)
			uc.uc_mcontext.gregs[i] = reg32(i);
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
