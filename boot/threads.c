/* Run the cache setup in thread_init before the security and zone layers. */
#define label_init threads_ready
_Noreturn void threads_ready(void);
#include <disp/thread.c>
#undef label_init

#include <vm/seg_kmem.h>
#include "host.h"

extern struct classfuncs sys_classfuncs;
kmutex_t pidlock;
int nthread = 1;

/* Both threads have the same SYS priority. Put the caller behind its
 * peer, then let the common dispatcher pick the head of the queue. */
static void
handoff(void)
{
	kthread_t *self = curthread;
	disp_t *dp = CPU->cpu_disp;
	volatile uintptr_t marker = (uintptr_t)self;
	if (dp->disp_nrunnable != 1 || dp->disp_maxrunpri != self->t_pri ||
	    (uintptr_t)&marker < (uintptr_t)self->t_stkbase ||
	    (uintptr_t)&marker >= (uintptr_t)self->t_stk)
		__builtin_trap();
	thread_lock(self);
	THREAD_TRANSITION(self);
	CL_SETRUN(self);
	thread_unlock_nopreempt(self);
	swtch();
	if (marker != (uintptr_t)curthread || curthread != self)
		__builtin_trap();
}

static unsigned progress;

static void
worker(void)
{
	if (curthread == &t0 || curproc != &p0 || curthread->t_lwp != NULL ||
	    mutex_owner(&ualock) != &t0 || mutex_tryenter(&ualock))
		__builtin_trap();
	progress = 1;
	handoff();
	if (progress != 2)
		__builtin_trap();
	if (use_archive)
		read_archive();
	progress = 3;
}

_Noreturn void
threads_ready(void)
{
	size_t size = 256 * 1024;
	caddr_t stack = vmem_alloc(heap_arena, size, VM_NOSLEEP);
	if (!stack)
		__builtin_trap();
	t0.t_clfuncs = &sys_classfuncs.thread;
	t0.t_cid = syscid;
	t0.t_proj = project_hold(proj0p);
	t0.t_ts = kmem_cache_alloc(turnstile_cache, KM_SLEEP);
	LOCK_INIT_HELD(&transition_lock);
	cp_default.cp_kp_queue.disp_maxrunpri = -1;
	kthread_t *t = thread_create(stack, size, worker, NULL, 0, &p0,
	    TS_RUN, t0.t_pri);
	if (t->t_state != TS_RUN || t->t_lpl != t0.t_lpl ||
	    t0.t_next != t || t->t_next != &t0 || nthread != 2 ||
	    t->t_proj != t0.t_proj || t->t_ts == t0.t_ts ||
	    t->t_clfuncs != t0.t_clfuncs)
		__builtin_trap();
	handoff();
	if (progress != 1 || t->t_state != TS_RUN)
		__builtin_trap();
	progress = 2;
	handoff();
	if (progress != 3 || t->t_state != TS_STOPPED || t->t_lockp != &stop_lock ||
	    CPU->cpu_disp->disp_nrunnable || CPU->cpu_disp->disp_maxrunpri != -1 ||
	    !mutex_owned(&ualock))
		__builtin_trap();
	report(9, CPU->cpu_stats.sys.pswitch, CPU->cpu_disp->disp_nrunnable);
	host_stop();
}
