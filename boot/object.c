/* Read-only boot archive adapter for the i386 mmapobj result ABI. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/elf.h>
#include <sys/mman.h>
#include <sys/errno.h>
#include <sys/vmem.h>
#include <vm/seg_kmem.h>

extern int read_object(unsigned, void **, size_t *);
__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);
__attribute__((import_module("user"), import_name("segment")))
extern void segment(uint32_t, uint32_t, const void *, uint32_t, uint32_t);

#define MAX_LOAD 16
uint32_t object_base = 0x60000000;

static int
map_elf(void *data, size_t size, uint32_t dest, uint32_t count)
{
	Elf32_Ehdr *eh = data;
	if (size < sizeof (*eh) || eh->e_ident[EI_MAG0] != ELFMAG0 ||
	    eh->e_ident[EI_MAG1] != ELFMAG1 || eh->e_ident[EI_MAG2] != ELFMAG2 ||
	    eh->e_ident[EI_MAG3] != ELFMAG3 || eh->e_ident[EI_CLASS] != ELFCLASS32 ||
	    eh->e_ident[EI_DATA] != ELFDATA2LSB || eh->e_type != ET_DYN ||
	    eh->e_machine != EM_386 || eh->e_phentsize != sizeof (Elf32_Phdr) ||
	    eh->e_phoff % 4 || eh->e_phoff + eh->e_phnum * sizeof (Elf32_Phdr) > size)
		return ENOEXEC;
	Elf32_Phdr *ph = (Elf32_Phdr *)((char *)data + eh->e_phoff);
	mmapobj_result32_t maps[MAX_LOAD];
	uint32_t offsets[MAX_LOAD];
	uint32_t n = 0, end = object_base;
	for (int i = 0; i < eh->e_phnum; i++) {
		Elf32_Phdr *p = &ph[i];
		if (p->p_type != PT_LOAD || !p->p_memsz)
			continue;
		uint64_t addr = (uint64_t)object_base + p->p_vaddr;
		uint32_t delta = addr & PAGEOFFSET;
		if (n == MAX_LOAD || (n == 0 && (p->p_offset || p->p_vaddr)) ||
		    !(p->p_flags & PF_R) || p->p_filesz > p->p_memsz ||
		    (uint64_t)p->p_offset + p->p_filesz > size ||
		    (p->p_offset & PAGEOFFSET) != delta ||
		    (addr & PAGEMASK) < end || addr + p->p_memsz > 0xc0000000)
			return ENOEXEC;
		end = addr + p->p_memsz;
		int prot = PROT_READ | (p->p_flags & PF_W ? PROT_WRITE : 0) |
		    (p->p_flags & PF_X ? PROT_EXEC : 0);
		maps[n] = (mmapobj_result32_t){addr - delta, p->p_memsz + delta,
		    p->p_filesz, delta, prot, n == 0 ? MR_HDR_ELF : 0};
		offsets[n++] = p->p_offset - delta;
	}
	if (!n)
		return ENOEXEC;
	uint32_t capacity = 0;
	if (count > UINT32_MAX - 3)
		return EFAULT;
	for (int i = 0; i < 4; i++) {
		int b = load8(count + i);
		if (b < 0)
			return EFAULT;
		capacity |= (uint32_t)b << (8 * i);
	}
	if (copyout(&n, (void *)(uintptr_t)count, sizeof (n)))
		return EFAULT;
	if (n > capacity)
		return E2BIG;
	if (copyout(maps, (void *)(uintptr_t)dest, n * sizeof (*maps)))
		return EFAULT;
	for (int i = 0; i < n; i++) {
		mmapobj_result32_t *m = &maps[i];
		segment(m->mr_addr, m->mr_msize, (char *)data + offsets[i],
		    m->mr_fsize + m->mr_offset, m->mr_prot);
	}
	object_base = (end + 65535) & ~65535U;
	return 0;
}

__attribute__((export_name("mapObject")))
int
map_object(unsigned fd, unsigned flags, uint32_t dest, uint32_t count, uint32_t arg)
{
	if (flags != MMOBJ_INTERPRET || arg)
		return -EINVAL;
	void *data;
	size_t len;
	int error = read_object(fd, &data, &len);
	if (error)
		return -error;
	error = map_elf(data, len, dest, count);
	vmem_free(heap_arena, data, len);
	return -error;
}

extern int reserve(uint32_t, uint32_t, int, int, int, int);

/* Snapshot immutable PI data (e.g. locale tables) without moving the
 * descriptor offset. Do not emulate faults for mappings beyond EOF. */
__attribute__((export_name("mapFile")))
int
map_file(uint32_t hint, uint32_t len, int prot, int flags, int fd, uint32_t off)
{
	if (hint || !len || (off & PAGEOFFSET))
		return -EINVAL;
	flags &= ~_MAP_NEW;
	if (prot != PROT_READ || (flags != MAP_PRIVATE && flags != MAP_SHARED))
		return -ENOTSUP;
	void *data;
	size_t size;
	int error = read_object(fd, &data, &size);
	if (error)
		return -error;
	int base = -EINVAL;
	if ((uint64_t)off + len <= size) {
		base = reserve(0, len, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (base > 0) {
			size_t n = P2ROUNDUP((size_t)len, PAGESIZE);
			if (n > size - off)
				n = size - off;
			segment(base, len, (char *)data + off, n, prot);
		}
	}
	vmem_free(heap_arena, data, size);
	return base;
}
