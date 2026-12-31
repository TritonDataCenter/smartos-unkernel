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

static kmutex_t gate;
static kcondvar_t ready;
extern void idle_until_timeout(void);

/* sys_nullsys has no parameters. Wasm checks indirect call signatures. */
static void sys_sleep(kthread_t *t) {}


static void
worker(void)
{
	if (curthread == &t0 || curproc != &p0 || curthread->t_lwp != NULL ||
	    mutex_owner(&ualock) != &t0 || mutex_tryenter(&ualock))
		__builtin_trap();
	mutex_enter(&gate);
	clock_t left = cv_timedwait(&ready, &gate, ddi_get_lbolt() + 6000);
	if (left <= 0 || !mutex_owned(&gate) || curthread->t_sleepq)
		__builtin_trap();
	report(10, curthread->t_did, left);
	hrtime_t then = gethrtime();
	left = cv_timedwait_hires(&ready, &gate, nsec_per_tick, nsec_per_tick, 0);
	hrtime_t elapsed = gethrtime() - then;
	if (left != -1 || elapsed < nsec_per_tick || !mutex_owned(&gate) ||
	    curthread->t_sleepq || curthread->t_wchan)
		__builtin_trap();
	mutex_exit(&gate);
	report(11, curthread->t_did, elapsed / 1000000);
	if (use_archive)
		read_archive();
}

static void
check_asleep(kthread_t *t)
{
	if (t->t_state != TS_SLEEP || !t->t_sleepq || t->t_wchan != (caddr_t)&ready ||
	    mutex_owner(&gate) || CPU->cpu_disp->disp_nrunnable)
		__builtin_trap();
}

_Noreturn void
threads_ready(void)
{
	size_t size = 256 * 1024;
	caddr_t stack = vmem_alloc(heap_arena, size, VM_NOSLEEP);
	if (!stack)
		__builtin_trap();
	cv_init(&ready, NULL, CV_DEFAULT, NULL);
	mutex_init(&gate, NULL, MUTEX_DEFAULT, NULL);
	sys_classfuncs.thread.cl_sleep = sys_sleep;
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
	check_asleep(t);
	mutex_enter(&gate);
	cv_signal(&ready);
	mutex_exit(&gate);
	handoff();
	check_asleep(t);
	idle_until_timeout();
	handoff();
	cv_destroy(&ready);
	mutex_destroy(&gate);
	if (t->t_state != TS_STOPPED || t->t_lockp != &stop_lock ||
	    CPU->cpu_disp->disp_nrunnable || CPU->cpu_disp->disp_maxrunpri != -1 ||
	    !mutex_owned(&ualock))
		__builtin_trap();
	report(9, CPU->cpu_stats.sys.pswitch, CPU->cpu_disp->disp_nrunnable);
	host_stop();
}
