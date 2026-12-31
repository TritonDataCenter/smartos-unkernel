/* Limit the kmem_init path to its two cache construction passes. */
#define streams_msg_init stop_before_streams
_Noreturn void stop_before_streams(void);
#include <os/kmem.c>
#undef streams_msg_init

#include <sys/disp.h>
#include <sys/var.h>
#include "host.h"

struct var v;

_Noreturn void
stop_before_streams(void)
{
	unsigned caches = 0;
	for (kmem_cache_t *cp = list_head(&kmem_caches); cp != NULL;
	    cp = list_next(&kmem_caches, cp))
		caches++;
	report(4, caches, vmem_size(heap_arena, VMEM_ALLOC));

	/* Exercise the per-CPU dispatcher initialization against the actual
	 * slab allocator. Scheduling classes do not run at this checkpoint. */
	mutex_enter(&cpu_lock);
	v.v_nglobpris = MAXCLSYSPRI + 1 + LOCK_LEVEL;
	disp_cpu_init(CPU);
	mutex_exit(&cpu_lock);
	disp_t *dp = CPU->cpu_disp;
	if (!dp->disp_q || !dp->disp_qactmap || dp->disp_cpu != CPU ||
	    dp->disp_npri != v.v_nglobpris || dp->disp_nrunnable != 0 ||
	    dp->disp_q_limit != dp->disp_q + v.v_nglobpris ||
	    dp->disp_maxrunpri != -1 || dp->disp_max_unbound_pri != -1)
		__builtin_trap();
	for (int i = 0; i < dp->disp_npri; ++i) {
		if (dp->disp_q[i].dq_first || dp->disp_q[i].dq_last ||
		    dp->disp_q[i].dq_sruncnt || BT_TEST(dp->disp_qactmap, i))
			__builtin_trap();
	}
	report(5, dp->disp_npri, dp->disp_nrunnable);
	if (use_archive)
		read_archive();
	host_stop();
}
