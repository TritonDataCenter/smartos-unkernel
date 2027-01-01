#include <sys/param.h>
#include <sys/systm.h>
#include <sys/cpuvar.h>
#include <sys/lgrp.h>
#include <sys/atomic.h>
#include <sys/uadmin.h>
#include <sys/cpupart.h>
#include <sys/proc.h>
#include <vm/seg_kmem.h>

void atomic_inc_32(volatile uint32_t *p) { ++*p; }
int lgrp_plat_max_lgrps(void) { return 1; }
lgrp_handle_t lgrp_plat_root_hand(void) { return LGRP_DEFAULT_HANDLE; }
lgrp_handle_t lgrp_plat_cpu_to_hand(processorid_t id)
{
	if (id != 0)
		__builtin_trap();
	return LGRP_DEFAULT_HANDLE;
}
int lgrp_plat_latency(lgrp_handle_t a, lgrp_handle_t b) { return 0; }
void lgrp_plat_init(lgrp_init_stages_t stage) {}
void lgrp_plat_config(lgrp_config_flag_t event, uintptr_t resource)
{
	if ((cpu_t *)resource != CPU || (event != LGRP_CONFIG_CPU_ADD &&
	    event != LGRP_CONFIG_CPU_ONLINE))
		__builtin_trap();
}

#include "host.h"
extern int boot_heap(unsigned);
extern void kmem_init(void);
unsigned heap_mib;

_Noreturn void
startup(void)
{
	if (mutex_owner(&ualock) != &t0 || CPU->cpu_thread != &t0 ||
	    lgrp_root == NULL || lgrp_root->lgrp_cpu != CPU ||
	    lgrp_root->lgrp_cpucnt != 1 || t0.t_lpl != CPU->cpu_lpl)
		__builtin_trap();
	if (cpu_list != CPU || CPU->cpu_self != CPU || curproc != &p0 ||
	    t0.t_lwp != &lwp0 || lwp0.lwp_thread != &t0 ||
	    t0.t_state != TS_ONPROC || CPU->cpu_lpl->lpl_cpus != CPU)
		__builtin_trap();
	report(1, CPU->cpu_id, t0.t_tid);
	report(2, lgrp_root->lgrp_id, lgrp_root->lgrp_cpucnt);
	if (!boot_heap(heap_mib)) {
		report(15, heap_mib, 0);
		__builtin_trap();
	}
	report(3, physmem, vmem_size(heap_arena, VMEM_FREE));
	kmem_init();
	__builtin_trap();
}

struct lgrp_stats lgrp_stats[1];
lgrp_t *lgrp_plat_alloc(lgrp_id_t id) { return NULL; }
void assfail(const char *expr, const char *file, int line) { __builtin_trap(); }
void assfail3(const char *expr, uintmax_t lhs, const char *op, uintmax_t rhs,
    const char *file, int line) { assfail(expr, file, line); }
