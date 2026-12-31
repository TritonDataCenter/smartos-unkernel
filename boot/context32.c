/* The single initial LWP has an empty signal mask and a fixed user stack. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/ucontext.h>
#include <sys/resource.h>

__attribute__((import_module("user"), import_name("reg32")))
extern uint32_t reg32(unsigned);
__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);

static caddr32_t ustack;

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
		uc.uc_stack.ss_sp = bottom;
		uc.uc_stack.ss_size = top - bottom;
		for (int i = 0; i < _NGREG32; i++)
			uc.uc_mcontext.gregs[i] = reg32(i);
		uc.uc_mcontext.gregs[EAX] = 0;
		uc.uc_mcontext.gregs[EFL] &= ~1;
		return -copyout(&uc, dst, sizeof (uc));
	}
	case GETUSTACK:
		return -copyout(&ustack, dst, sizeof (ustack));
	case SETUSTACK:
		if (addr > UINT32_MAX - sizeof (stack32_t) + 1)
			return -EFAULT;
		for (int i = 0; i < sizeof (stack32_t); ++i)
			if (load8(addr + i) < 0)
				return -EFAULT;
		ustack = addr;
		return 0;
	default:
		return -ENOTSUP;
	}
}
