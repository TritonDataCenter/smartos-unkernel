/* Only the separate user-mode probe runs without the kernel caches. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kmem.h>
#include <sys/cmn_err.h>
#include <sys/thread.h>

kthread_t *threadp(void) { return &t0; }

hrtime_t gethrtime(void) { return 0; }
void cv_init(kcondvar_t *c, char *s, kcv_type_t kind, void *arg) { bzero(c, sizeof (*c)); }
void cv_broadcast(kcondvar_t *c) {}
void cv_destroy(kcondvar_t *c) {}
void cv_wait(kcondvar_t *c, kmutex_t *m) { __builtin_trap(); }

void kmem_reap(void) {}
void kmem_reap_idspace(void) {}
void *kmem_cache_alloc(kmem_cache_t *c, int flags) { __builtin_trap(); }
void kmem_cache_free(kmem_cache_t *c, void *p) { __builtin_trap(); }
void kmem_cache_destroy(kmem_cache_t *c) { __builtin_trap(); }
kmem_cache_t *
kmem_cache_create(char *name, size_t size, size_t align,
    int (*ctor)(void *, void *, int), void (*dtor)(void *, void *),
    void (*reclaim)(void *), void *arg, vmem_t *arena, int flags)
{
	__builtin_trap();
}

char *sprintf(char *buf, const char *fmt, ...) { __builtin_trap(); }

/* vmem_create_common copies the arena name with "%s". */
size_t
snprintf(char *buf, size_t n, const char *fmt, ...)
{
	if (fmt[0] != '%' || fmt[1] != 's' || fmt[2] != 0)
		__builtin_trap();
	__builtin_va_list args;
	__builtin_va_start(args, fmt);
	const char *s = __builtin_va_arg(args, const char *);
	__builtin_va_end(args);
	size_t len = strlen(s);
	if (n != 0) {
		size_t used = len < n ? len : n - 1;
		bcopy(s, buf, used);
		buf[used] = 0;
	}
	return len;
}
