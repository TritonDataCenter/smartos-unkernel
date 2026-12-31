/* Services for a single boot thread, before the scheduler and kmem exist.
 * Unsupported paths trap instead of pretending a wait or allocation worked. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/thread.h>
#include <sys/kmem.h>
#include <sys/kstat.h>
#include <sys/bitmap.h>
#include <sys/atomic.h>
#include <sys/cmn_err.h>

kthread_t t0;
kthread_t *panic_thread;
kthread_t *threadp(void) { return &t0; }

uint32_t atomic_inc_32_nv(volatile uint32_t *p) { return ++*p; }
int highbit(ulong_t x) { return x ? 64 - __builtin_clzl(x) : 0; }
int lowbit(ulong_t x) { return x ? 1 + __builtin_ctzl(x) : 0; }
void bzero(void *dst, size_t n) { __builtin_memset(dst, 0, n); }
void bcopy(const void *src, void *dst, size_t n) { __builtin_memmove(dst, src, n); }

void
mutex_init(kmutex_t *m, char *name, kmutex_type_t type, void *arg)
{
	m->_opaque[0] = NULL;
}

kthread_t *
mutex_owner(const kmutex_t *m)
{
	return m->_opaque[0];
}

void
mutex_enter(kmutex_t *m)
{
	if (mutex_owner(m) != NULL)
		__builtin_trap();
	m->_opaque[0] = curthread;
}

void
mutex_exit(kmutex_t *m)
{
	if (mutex_owner(m) != curthread)
		__builtin_trap();
	m->_opaque[0] = NULL;
}

void mutex_destroy(kmutex_t *m) { if (mutex_owner(m)) __builtin_trap(); }
void cv_init(kcondvar_t *c, char *s, kcv_type_t kind, void *arg) { bzero(c, sizeof (*c)); }
void cv_broadcast(kcondvar_t *c) {}
void cv_destroy(kcondvar_t *c) {}
void cv_wait(kcondvar_t *c, kmutex_t *m) { __builtin_trap(); }

/* No kernel statistics or stack tracing at this stage. */
kstat_t *
kstat_create(const char *m, int i, const char *n, const char *cl,
    uchar_t t, uint_t count, uchar_t f)
{
	return NULL;
}

void kstat_install(kstat_t *k) { __builtin_trap(); }
void kstat_delete(kstat_t *k) { if (k) __builtin_trap(); }
int getpcstack(pc_t *stack, int n) { return 0; }
hrtime_t gethrtime(void) { return 0; }
void panic(const char *fmt, ...) { __builtin_trap(); }
void cmn_err(int level, const char *fmt, ...) { __builtin_trap(); }

size_t
strlen(const char *s)
{
	size_t n = 0;
	while (s[n] != 0)
		n++;
	return n;
}
