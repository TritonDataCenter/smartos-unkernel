/* Native signal delivery at a yielded job boundary. kwemu preserves SIMD
 * outside the integer register set. See illumos intel/os/sendsig.c. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/cred_impl.h>
#include <sys/ucontext.h>
#include "host.h"

static gregset_t gregs;
static int active[BOOT_CHILDREN + 1];

void
reset_signal64(void)
{
	active[boot_slot] = 0;
}

/* Only one worker is inside this synchronous register transfer. */
__attribute__((export_name("signalRegisters")))
uintptr_t
signal_registers(void)
{
	return (uintptr_t)gregs;
}

struct sigframe64 {
	uint64_t retaddr, signo, sip;
};

__attribute__((export_name("deliverSignal64")))
int
deliver_signal64(int sig, uint32_t bottom, uint32_t top, int waiting)
{
	if (curproc->p_model != DATAMODEL_LP64 || sig <= 0 || sig >= NSIG)
		return -EINVAL;
	user_t *u = PTOU(curproc);
	uintptr_t handler = (uintptr_t)u->u_signal[sig - 1];
	if (handler <= 1 || handler > UINT32_MAX || active[boot_slot] ||
	    sigismember(&curthread->t_hold, sig) || sigismember(&u->u_sigonstack, sig))
		return -ENOTSUP;
	/* Retain the 128 byte red zone, align ucontext to 16 bytes, and
	 * enter the handler with rsp congruent to 8 modulo 16. */
	uint64_t sp = gregs[REG_RSP];
	if (sp > top || sp < bottom + 128 + sizeof (siginfo_t) +
	    sizeof (ucontext_t) + sizeof (struct sigframe64) + 16)
		return -EFAULT;
	uintptr_t sip = (sp - 128 - sizeof (siginfo_t)) & ~15U;
	uintptr_t ucp = (sip - sizeof (ucontext_t)) & ~15U;
	uintptr_t fp = ucp - sizeof (struct sigframe64);
	struct sigframe64 frame = { UINT64_MAX, sig, sip };
	siginfo_t info = { 0 };
	info.si_signo = sig;
	info.si_code = SI_USER;
	info.si_pid = curproc->p_ppid;
	info.si_uid = curproc->p_parent->p_cred->cr_ruid;
	ucontext_t uc = { 0 };
	uc.uc_flags = UC_SIGMASK | UC_STACK | UC_CPU;
	sigktou(&curthread->t_hold, &uc.uc_sigmask);
	uc.uc_stack.ss_sp = (void *)(uintptr_t)bottom;
	uc.uc_stack.ss_size = top - bottom;
	bcopy(gregs, uc.uc_mcontext.gregs, sizeof (gregs));
	if (waiting) {
		uc.uc_mcontext.gregs[REG_RAX] = EINTR;
		uc.uc_mcontext.gregs[REG_RFL] |= 1;
	}
	if (copyout(&info, (void *)sip, sizeof (info)) ||
	    copyout(&uc, (void *)ucp, sizeof (uc)) ||
	    copyout(&frame, (void *)fp, sizeof (frame)))
		return -EFAULT;
	sigorset(&curthread->t_hold, &u->u_sigmask[sig - 1]);
	if (!sigismember(&u->u_signodefer, sig))
		sigaddset(&curthread->t_hold, sig);
	if (sigismember(&u->u_sigresethand, sig)) {
		mutex_enter(&curproc->p_lock);
		setsigact(sig, SIG_DFL, &nullsmask, 0);
		mutex_exit(&curproc->p_lock);
	}
	gregs[REG_RIP] = handler;
	gregs[REG_RSP] = fp;
	gregs[REG_RDI] = sig;
	gregs[REG_RSI] = sip;
	gregs[REG_RDX] = ucp;
	gregs[REG_RFL] = 0x202;
	active[boot_slot] = 1;
	return 0;
}

__attribute__((export_name("restoreContext64")))
int
restore_context64(uint32_t addr)
{
	ucontext_t uc;
	if (!active[boot_slot])
		return -ENOTSUP;
	if (copyin((void *)(uintptr_t)addr, &uc,
	    __builtin_offsetof(ucontext_t, uc_mcontext.fpregs)))
		return -EFAULT;
	if (!(uc.uc_flags & UC_CPU) ||
	    (uc.uc_flags & ~(UC_CPU | UC_SIGMASK | UC_STACK)))
		return -ENOTSUP;
	if (uc.uc_flags & UC_SIGMASK)
		sigutok(&uc.uc_sigmask, &curthread->t_hold);
	bcopy(uc.uc_mcontext.gregs, gregs, sizeof (gregs));
	reset_signal64();
	return 0;
}
