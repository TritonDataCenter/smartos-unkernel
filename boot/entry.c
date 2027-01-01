/*
 * Enter the common kernel main with a single CPU. This target ends inside
 * startup. Let the compiler discard the later, currently unlinked phases.
 */
#include <sys/lgrp.h>
#include <sys/systm.h>
#include <sys/cpupart.h>
#include <sys/disp.h>
#include <sys/uadmin.h>
#include <vm/as.h>

_Noreturn void startup(void);
__attribute__((noinline)) void main(void);
extern char __stack_low[], __stack_high[];
__attribute__((always_inline)) void lgrp_init(lgrp_init_stages_t);
__attribute__((always_inline)) void lgrp_config(lgrp_config_flag_t, uintptr_t, uintptr_t);
#include <os/lgrp.c>
#include <os/main.c>
#include "host.h"
unsigned use_archive;

static cpu_t boot_cpu;
cpu_t *cpu[NCPU] = { &boot_cpu };
cpupart_t cp_default;
extern disp_t cpu0_disp;
proc_t p0;
struct plock p0lock;
klwp_t lwp0;
struct as kas;
kmutex_t ualock;
hrtime_t pool_cpu_mod;	/* cpu_set_state() records the last state change */

cpu_t *curcpup(void) { return cpu[0]; }
kthread_t *threadp(void) { return CPU->cpu_thread; }

__attribute__((export_name("boot")))
void
boot(unsigned mib, unsigned archive)
{
	extern unsigned heap_mib;
	cpu_t *cp = CPU;
	heap_mib = mib;
	use_archive = archive;
	if (cp->cpu_self != NULL)
		__builtin_trap();
	cp->cpu_self = cp;
	cp->cpu_thread = cp->cpu_dispthread = cp->cpu_idle_thread = &t0;
	cp->cpu_flags = CPU_READY | CPU_RUNNING | CPU_EXISTS | CPU_ENABLE;
	cp->cpu_disp = &cpu0_disp;
	cpu0_disp.disp_cpu = cp;
	t0.t_stkbase = __stack_low;
	t0.t_stk = __stack_high;
	t0.t_cpu = cp;
	t0.t_pri = cp->cpu_dispatch_pri = MAXCLSYSPRI - 3;
	t0.t_disp_queue = cp->cpu_disp;
	t0.t_cpupart = &cp_default;
	t0.t_schedflag = TS_LOAD | TS_DONT_SWAP;
	t0.t_bind_cpu = PBIND_NONE;
	t0.t_bind_pset = PS_NONE;
	t0.t_next = t0.t_prev = t0.t_forw = t0.t_back = &t0;
	t0.t_procp = &p0;
	t0.t_plockp = &p0lock.pl_lock;
	t0.t_lwp = &lwp0;
	THREAD_ONPROC(&t0, cp);
	LOCK_INIT_HELD(&t0.t_lock);
	cp->cpu_lwp = &lwp0;
	lwp0.lwp_thread = &t0;
	lwp0.lwp_procp = &p0;
	t0.t_tid = p0.p_lwpcnt = p0.p_lwprcnt = p0.p_lwpid = 1;
	p0.p_stat = SRUN;
	p0.p_flag = SSYS;
	p0.p_tlist = &t0;
	p0.p_as = &kas;
	p0.p_lockp = &p0lock;
	p0.p_t1_lgrpid = p0.p_tr_lgrpid = LGRP_NONE;
	max_ncpus = boot_max_ncpus = boot_ncpus = 1;
	max_cpuid = cp->cpu_id;
	cpu_list_init(cp);
	/* Match the i86pc processor_info ABI. There is no fixed clock rate. */
	processor_info_t *pi = &cp->cpu_type_info;
	(void) strlcpy(pi->pi_processor_type, "i386", sizeof (pi->pi_processor_type));
	(void) strlcpy(pi->pi_fputypes, "i387 compatible", sizeof (pi->pi_fputypes));
	mutex_enter(&cpu_lock);
	cpu_set_state(cp);
	mutex_exit(&cpu_lock);
	lgrp_init(LGRP_INIT_STAGE1);
	main();
}
