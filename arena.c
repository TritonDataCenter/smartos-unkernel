#include <sys/param.h>
#include <sys/vmem.h>
#include <sys/mman.h>
#include <sys/errno.h>

/* Kernel metadata is directly addressable in wasm linear memory. The
 * anonymous arena, in contrast, names addresses in the i386 page table. */
static vmem_t *anon;
#ifdef SMARTOS_BOOT
#define ANON_SIZE (512 * 1024 * 1024)
#else
#define ANON_SIZE (4 * 1024 * 1024)
#endif

__attribute__((export_name("initArenas")))
int
init_arenas(void)
{
	if (anon != NULL)
		return 0;
#ifndef SMARTOS_BOOT
	static _Alignas(4096) char heap[1024 * 1024];
	if (!vmem_init("heap", heap, sizeof (heap), 4096, vmem_alloc, vmem_free))
		return 0;
#endif
	anon = vmem_create("anon", (void *)0x40000000, ANON_SIZE, 4096,
	    NULL, NULL, NULL, 0, VM_NOSLEEP);
	return anon != NULL;
}

__attribute__((export_name("reserve")))
int
reserve(uint32_t hint, uint32_t len, int prot, int flags, int fd, int off)
{
	flags &= ~(_MAP_NEW | MAP_NORESERVE);
	size_t align = 4096;
	if (flags & MAP_ALIGN) {
		flags &= ~MAP_ALIGN;
		if (hint != 0) {
			if (hint < 4096 || (hint & (hint - 1)))
				return -EINVAL;
			align = hint;
		}
	}
	/* An address without MAP_FIXED or MAP_ALIGN is only a preference.
	 * The shared arena chooses a free range instead. */
	if (!anon || !len || fd != -1 || off ||
	    flags != (MAP_PRIVATE | MAP_ANON) ||
	    (prot & ~7) || (prot && !(prot & PROT_READ)))
		return -EINVAL;
	if (len > ANON_SIZE)
		return -ENOMEM;
	void *base = vmem_xalloc(anon, len, align, 0, 0, NULL, NULL, VM_NOSLEEP);
	return base ? (int)(uintptr_t)base : -ENOMEM;
}

__attribute__((export_name("release")))
void
release(uint32_t base, uint32_t len)
{
	vmem_free(anon, (void *)(uintptr_t)base, len);
}
