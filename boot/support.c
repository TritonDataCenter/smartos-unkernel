#include <sys/param.h>
#include <sys/systm.h>
#include <sys/atomic.h>
#include <sys/kstat.h>
#include <sys/modctl.h>
#include <sys/reboot.h>
#include <sys/vmsystm.h>
#include <vm/seg_kmem.h>
#include <vm/seg.h>

/* WebAssembly memory is little endian. XDR uses network byte order. */
uint32_t htonl(uint32_t n) { return __builtin_bswap32(n); }
uint32_t ntohl(uint32_t n) { return __builtin_bswap32(n); }

int boothowto;
struct seg kvseg;
char *volatile panicstr;

/* A single, fully resident heap. No firmware address space, large
 * pages, statistics backend or /etc/system tunables in early boot. */
void kstat_init(void) {}
void mod_read_system_file(int ask) { if (ask) __builtin_trap(); }
int segkmem_lpsetup(void) { return 0; }
void *boot_virt_alloc(void *p, size_t n) { __builtin_trap(); }
void *segkmem_alloc(vmem_t *a, size_t n, int flags)
{
	return vmem_alloc(a, n, flags);
}
void segkmem_free(vmem_t *a, void *p, size_t n)
{
	vmem_free(a, p, n);
}

int mutex_owned(const kmutex_t *m) { return mutex_owner(m) == curthread; }
int mutex_tryenter(kmutex_t *m)
{
	if (mutex_owner(m))
		return 0;
	mutex_enter(m);
	return 1;
}

uint32_t
atomic_cas_32(volatile uint32_t *p, uint32_t expected, uint32_t value)
{
	uint32_t old = *p;
	if (expected == old)
		*p = value;
	return old;
}
void atomic_inc_64(volatile uint64_t *p) { ++*p; }

/* No native call PCs, symbolizer or preemption during early allocation. */
caddr_t caller(void) { return NULL; }
char *kobj_getsymname(uintptr_t pc, ulong_t *off) { return NULL; }
void kpreempt(int where) { __builtin_trap(); }
void printf(const char *fmt, ...) { __builtin_trap(); }
void hrt2ts(hrtime_t hrt, timestruc_t *ts)
{
	ts->tv_sec = hrt / NANOSEC;
	ts->tv_nsec = hrt % NANOSEC;
}
