#include <sys/param.h>
#include <sys/vmem.h>
#include <sys/mman.h>
#include <sys/errno.h>

/* Kernel metadata is directly addressable in wasm linear memory. The
 * anonymous arena, in contrast, names addresses in the i386 page table. */
static vmem_t *anon;
#define ANON_SIZE (4 * 1024 * 1024)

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
	if (!anon || hint || !len || fd != -1 || off ||
	    flags != (MAP_PRIVATE | MAP_ANON) ||
	    (prot & ~7) || !(prot & PROT_READ))
		return -EINVAL;
	if (len > ANON_SIZE)
		return -ENOMEM;
	void *base = vmem_alloc(anon, len, VM_NOSLEEP);
	return base ? (int)(uintptr_t)base : -ENOMEM;
}

__attribute__((export_name("release")))
void
release(uint32_t base, uint32_t len)
{
	vmem_free(anon, (void *)(uintptr_t)base, len);
}
