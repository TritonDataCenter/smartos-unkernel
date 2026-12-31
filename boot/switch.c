#include <sys/param.h>
#include <sys/systm.h>
#include <sys/disp.h>
#include <sys/proc.h>
#include <sys/cpuvar.h>
#include "host.h"

extern void switch_stacks(long *, long, unsigned, unsigned, unsigned);

caddr_t
thread_stk_init(caddr_t top)
{
	if ((uintptr_t)top % 16)
		__builtin_trap();
	return top;
}

void
thread_load(kthread_t *t, void (*pc)(), caddr_t arg, size_t len)
{
	if (arg || len || pc != t->t_startpc)
		__builtin_trap();
	t->t_sp = (uintptr_t)t->t_stk;
}

void
thread_onproc(kthread_t *t, cpu_t *cp)
{
	THREAD_ONPROC(t, cp);
}

/* swtch() has already selected and dequeued next. Only the processor
 * context and the two stacks remain to transfer on this platform. */
void
resume(kthread_t *next)
{
	kthread_t *old = curthread;
	cpu_t *cp = CPU;
	if (next == old || next != cp->cpu_dispthread ||
	    next->t_cpu != cp || next->t_state != TS_ONPROC ||
	    (old->t_state != TS_RUN && old->t_state != TS_SLEEP &&
	    old->t_state != TS_STOPPED) ||
	    next->t_sp <= (long)next->t_stkbase || next->t_sp > (long)next->t_stk ||
	    (next->t_sp & 15))
		__builtin_trap();
	lock_clear(&old->t_lock);
	lock_set(&next->t_lock);
	cp->cpu_thread = next;
	cp->cpu_lwp = next->t_lwp;
	report(8, old->t_did, next->t_did);
	switch_stacks(&old->t_sp, next->t_sp, old->t_did, next->t_did,
	    old->t_state == TS_STOPPED);
	if (curthread != old || old->t_state != TS_ONPROC ||
	    !LOCK_HELD(&old->t_lock) || cp->cpu_lwp != old->t_lwp)
		__builtin_trap();
}

__attribute__((export_name("enterThread")))
void
enter_thread(void)
{
	kthread_t *t = curthread;
	if (!t || t == &t0 || !t->t_startpc || t->t_state != TS_ONPROC)
		__builtin_trap();
	t->t_startpc();
	thread_lock(t);
	thread_stop(t);
	swtch();
	__builtin_trap();
}
