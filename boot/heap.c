#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vmem.h>
#include <vm/seg_kmem.h>

char *kernelheap, *ekernelheap;
vmem_t *heap_arena;
pgcnt_t physmem;

/* The wasm memory grows in 64 KiB units. All heap pages have permanent
 * backing, so importing a range only needs an address reservation. */
int
boot_heap(unsigned mib)
{
	if (heap_arena || mib < 4 || mib > 8192)
		return 0;
	size_t bytes = (size_t)mib << 20;
	size_t base = __builtin_wasm_memory_grow(0, bytes >> 16);
	if (base == (size_t)-1)
		return 0;
	kernelheap = (char *)(base << 16);
	ekernelheap = kernelheap + bytes;
	physmem = bytes / PAGESIZE;
	heap_arena = vmem_init("heap", kernelheap, bytes, PAGESIZE,
	    vmem_alloc, vmem_free);
	if (!heap_arena)
		return 0;

	size_t before = vmem_size(heap_arena, VMEM_FREE);
	volatile uint32_t *p = vmem_alloc(heap_arena, PAGESIZE, VM_NOSLEEP);
	if (!p || (uintptr_t)p % PAGESIZE || (char *)p < kernelheap ||
	    (char *)p + PAGESIZE > ekernelheap)
		return 0;
	*p = 0x5741534d;
	if (*p != 0x5741534d)
		return 0;
	*p = 0;
	vmem_free(heap_arena, (void *)p, PAGESIZE);
	return vmem_size(heap_arena, VMEM_FREE) == before;
}
