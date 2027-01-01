/* Early machine services for cooperative dispatch on a single CPU.
 * Interrupts and lock contention cannot be serviced here. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/disp.h>
#include <sys/atomic.h>
#include <sys/dtrace.h>
#include <sys/project.h>
#include <sys/pg.h>
#include <sys/smt.h>

pri_t minclsyspri = MINCLSYSPRI, maxclsyspri = MAXCLSYSPRI;
static kproject_t boot_project;
kproject_t *proj0p = &boot_project;
char wake_sched, wake_sched_sec;
dtrace_vtime_state_t dtrace_vtime_active;

void lock_set(lock_t *p)
{
	if (LOCK_HELD(p))
		__builtin_trap();
	LOCK_INIT_HELD(p);
}
void lock_clear(lock_t *p)
{
	if (!LOCK_HELD(p))
		__builtin_trap();
	LOCK_INIT_CLEAR(p);
}
int lock_try(lock_t *p) { lock_set(p); return 1; }
void lock_set_spl(lock_t *p, int pil, ushort_t *old)
{
	*old = 0;
	lock_set(p);
}
void lock_clear_splx(lock_t *p, int pil) { lock_clear(p); }
int splhigh(void) { return 0; }
int spl0(void) { return 0; }
void membar_enter(void) { __atomic_signal_fence(__ATOMIC_SEQ_CST); }
void membar_producer(void) { __atomic_signal_fence(__ATOMIC_RELEASE); }
void atomic_add_64(volatile uint64_t *p, int64_t n) { *p += n; }

/* No per-zone microstate accounting or processor groups yet. */
uint_t cpu_update_pct(kthread_t *t, hrtime_t now) { return t->t_pctcpu; }
void restore_mstate(kthread_t *t) { t->t_waitrq = 0; }
void pg_ev_thread_swtch(cpu_t *cp, hrtime_t now, kthread_t *a, kthread_t *b) {}
void pg_ev_thread_remain(cpu_t *cp, kthread_t *t) {}
void __dtrace_probe___cpu_sysinfo_nthreads(uint_t n, uint64_t *p, cpu_t *cp) {}
void __dtrace_probe___cpu_sysinfo_pswitch(uint_t n, uint64_t *p, cpu_t *cp) {}
void __dtrace_probe___sched_enqueue(uintptr_t t, uintptr_t dp, uintptr_t pos) {}
void __dtrace_probe___sched_dequeue(uintptr_t t, uintptr_t dp) {}
void __dtrace_probe___sched_remain__cpu(void) {}

/* No credentials, fork, interrupts, stealing or other CPUs in early boot. */
void crhold(cred_t *cr) { __builtin_trap(); }
void continuelwps(proc_t *p) { __builtin_trap(); }
void cpu_intr_swtch_enter(kthread_t *t) { __builtin_trap(); }
void cpu_intr_swtch_exit(kthread_t *t) { __builtin_trap(); }
void __dtrace_probe___cpu_sysinfo_intrblk(uint_t n, uint64_t *p, cpu_t *cp)
{
	__builtin_trap();
}
void poke_cpu(int id) { __builtin_trap(); }
pri_t smt_adjust_cpu_score(kthread_t *t, cpu_t *cpu, pri_t pri) { __builtin_trap(); }
int pg_cmt_can_migrate(cpu_t *a, cpu_t *b) { __builtin_trap(); }

void __dtrace_probe_steal(uintptr_t t, uintptr_t a, uintptr_t b) { __builtin_trap(); }
void __dtrace_probe_set__error(uintptr_t error) {}
void __dtrace_probe___sched_sleep(void) {}
void __dtrace_probe___sched_wakeup(uintptr_t t) {}
int new_mstate(kthread_t *t, int state) { __builtin_trap(); }
void waitq_setrun(kthread_t *t) { __builtin_trap(); }
