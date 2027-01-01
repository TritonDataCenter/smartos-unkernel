/* Serialized children can report exit without the general signal queue. */
#define sigcld_repost boot_sigcld_repost
#include <syscall/sigaction.c>
#undef sigcld_repost
#include <syscall/sigaltstack.c>
#include <sys/syscall.h>

extern int syscall_errno(void);
extern int64_t lwp_sigmask(int, uint_t, uint_t, uint_t, uint_t);
extern int sigpending(int, sigset_t *);
extern int sigprocmask(int, sigset_t *, sigset_t *);

void
boot_sigcld_repost(void)
{
	if (curproc->p_child && curproc->p_child->p_stat == SZOMB)
		sigaddset(&curproc->p_sig, SIGCLD);
}

__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);

int
copyin(const void *src, void *dst, size_t size)
{
	uintptr_t addr = (uintptr_t)src;
	for (size_t i = 0; i < size; i++) {
		int byte = addr <= UINT32_MAX ? load8(addr++) : -1;
		if (byte < 0)
			return EFAULT;
		((uint8_t *)dst)[i] = byte;
	}
	return 0;
}

__attribute__((export_name("signalCall")))
int
signal_call(int call, int which, uint32_t set, uint32_t old)
{
	void *in = (void *)(uintptr_t)set, *out = (void *)(uintptr_t)old;
	int rc;
	switch (call) {
	case SYS_sigpending: rc = sigpending(which, in); break;
	case SYS_sigaltstack:
		rc = curproc->p_model == DATAMODEL_LP64 ?
		    sigaltstack(in, out) : sigaltstack32(in, out);
		break;
	case SYS_sigaction:
		rc = curproc->p_model == DATAMODEL_LP64 ?
		    sigaction(which, in, out) : sigaction32(which, in, out);
		break;
	case SYS_sigprocmask: rc = sigprocmask(which, in, out); break;
	default: return -ENOSYS;
	}
	return rc ? -syscall_errno() : 0;
}

__attribute__((export_name("lwpMask")))
int64_t
lwp_mask(int how, uint_t a, uint_t b, uint_t c, uint_t d)
{
	return lwp_sigmask(how, a, b, c, d);
}
void
freeproc(proc_t *p)
{
	if (p->p_parent != curproc || p->p_stat != SZOMB)
		__builtin_trap();
	if (p->p_psibling)
		p->p_psibling->p_sibling = p->p_sibling;
	else
		curproc->p_child = p->p_sibling;
	if (p->p_sibling)
		p->p_sibling->p_psibling = p->p_psibling;
	p->p_sibling = p->p_psibling = NULL;
	p->p_stat = 0;
	if (!curproc->p_child)
		sigdelset(&curproc->p_sig, SIGCLD);
}
