/* Read-only boot archive adapter for the i386 and amd64 mmapobj result ABIs. */
#include <sys/param.h>
#include <sys/sysmacros.h>
#include <sys/systm.h>
#include <sys/elf.h>
#include <sys/mman.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <sys/filep.h>
#include <sys/bootvfs.h>
#include "sessions.h"

extern int open_object(unsigned, size_t *);
extern struct boot_fs_ops bufs_ops;
__attribute__((import_module("user"), import_name("load8")))
extern int load8(uint32_t);
__attribute__((import_module("user"), import_name("segment")))
extern void segment(uint32_t, uint32_t, const void *, uint32_t, uint32_t);

#define MAX_LOAD 16
uint32_t object_base = 0x60000000;

/* Read into a bounded buffer even for large shared objects. Each chunk
 * begins on a page boundary. segment() copies synchronously into kwemu. */
static int
map_range(int file, uint32_t offset, uint32_t addr, size_t length,
    size_t bytes, unsigned prot)
{
	static char chunk[128 * 1024];
	if (bufs_ops.fsw_lseek(file, offset, 0))
		return EIO;
	while (length) {
		unsigned n = bytes > sizeof (chunk) ? sizeof (chunk) : bytes;
		unsigned span = length > sizeof (chunk) ? sizeof (chunk) : length;
		if (n && bufs_ops.fsw_read(file, chunk, n) != n)
			return EIO;
		segment(addr, span, chunk, n, prot);
		length -= span;
		addr += span;
		bytes -= n;
	}
	return 0;
}

static int
map_elf(int file, size_t size, uint32_t dest, uint32_t count)
{
	int wide = curproc->p_model == DATAMODEL_LP64;
	union { Elf32_Ehdr i; Elf64_Ehdr a; } elf;
	size_t len = wide ? sizeof (elf.a) : sizeof (elf.i);
	if (size < len || bufs_ops.fsw_read(file, (char *)&elf, len) != len)
		return ENOEXEC;
	const unsigned char *id = elf.i.e_ident;
	size_t offset = wide ? elf.a.e_phoff : elf.i.e_phoff;
	unsigned nph = wide ? elf.a.e_phnum : elf.i.e_phnum;
	size_t entsize = wide ? sizeof (Elf64_Phdr) : sizeof (Elf32_Phdr);
	if (id[EI_MAG0] != ELFMAG0 || id[EI_MAG1] != ELFMAG1 ||
	    id[EI_MAG2] != ELFMAG2 || id[EI_MAG3] != ELFMAG3 ||
	    id[EI_CLASS] != (wide ? ELFCLASS64 : ELFCLASS32) ||
	    id[EI_DATA] != ELFDATA2LSB || elf.i.e_type != ET_DYN ||
	    elf.i.e_machine != (wide ? EM_AMD64 : EM_386) ||
	    (wide ? elf.a.e_phentsize : elf.i.e_phentsize) != entsize ||
	    !nph || nph > 128 || offset % 4 || offset > size ||
	    nph * entsize > size - offset)
		return ENOEXEC;
	union { Elf32_Phdr i[128]; Elf64_Phdr a[128]; } ph;
	size_t headers = nph * entsize;
	if (bufs_ops.fsw_lseek(file, offset, 0) ||
	    bufs_ops.fsw_read(file, (char *)&ph, headers) != headers)
		return EIO;
	mmapobj_result32_t maps[MAX_LOAD];
	uint32_t offsets[MAX_LOAD];
	uint32_t n = 0, end = object_base;
	for (unsigned i = 0; i < nph; i++) {
		Elf32_Phdr narrow;
		const Elf32_Phdr *p = &ph.i[i];
		if (wide) {
			const Elf64_Phdr *a = &ph.a[i];
			if (a->p_type != PT_LOAD)
				continue;
			if (a->p_vaddr > UINT32_MAX || a->p_memsz > UINT32_MAX ||
			    a->p_filesz > UINT32_MAX || a->p_offset > UINT32_MAX)
				return ENOEXEC;
			narrow = (Elf32_Phdr){ .p_type = PT_LOAD, .p_vaddr = a->p_vaddr,
			    .p_offset = a->p_offset, .p_filesz = a->p_filesz,
			    .p_memsz = a->p_memsz, .p_flags = a->p_flags };
			p = &narrow;
		}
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
	if (wide) {
		mmapobj_result_t native[MAX_LOAD];
		for (unsigned i = 0; i < n; i++) {
			const mmapobj_result32_t *m = &maps[i];
			native[i] = (mmapobj_result_t){(caddr_t)(uintptr_t)m->mr_addr,
			    m->mr_msize, m->mr_fsize, m->mr_offset, m->mr_prot, m->mr_flags};
		}
		if (copyout(native, (void *)(uintptr_t)dest, n * sizeof (*native)))
			return EFAULT;
	} else if (copyout(maps, (void *)(uintptr_t)dest, n * sizeof (*maps)))
		return EFAULT;
	for (int i = 0; i < n; i++) {
		mmapobj_result32_t *m = &maps[i];
		int err = map_range(file, offsets[i], m->mr_addr, m->mr_msize,
		    m->mr_fsize + m->mr_offset, m->mr_prot);
		if (err)
			return err;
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
	size_t len;
	int file = open_object(fd, &len);
	if (file < 0)
		return file;
	int error = map_elf(file, len, dest, count);
	bufs_ops.fsw_close(file);
	return -error;
}

extern void release(uint32_t, uint32_t);
extern int reserve(uint32_t, uint32_t, int, int, int, int);

/* Snapshot immutable PI data (e.g. locale tables) without moving the
 * descriptor offset. Do not emulate faults for mappings beyond EOF. */
__attribute__((export_name("mapFile")))
int
map_file(uint32_t hint, uint32_t len, int prot, int flags, int fd, uint32_t off)
{
	if (len > 8 * 1024 * 1024)
		return -ENOMEM;
	if (hint || !len || (off & PAGEOFFSET))
		return -EINVAL;
	flags &= ~_MAP_NEW;
	if (prot != PROT_READ || (flags != MAP_PRIVATE && flags != MAP_SHARED))
		return -ENOTSUP;
	if (tzsync_fd(fd)) {
		if (off || len > PAGESIZE)
			return -EINVAL;
		int base = reserve(0, len, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (base > 0)
			segment(base, len, tzsync_page, PAGESIZE, prot);
		return base;
	}
	size_t size;
	int file = open_object(fd, &size);
	if (file < 0)
		return file;
	int base = -EINVAL;
	if ((uint64_t)off + len <= size) {
		base = reserve(0, len, prot, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (base > 0) {
			size_t n = P2ROUNDUP((size_t)len, PAGESIZE);
			if (n > size - off)
				n = size - off;
			int error = map_range(file, off, base, len, n, prot);
			if (error) {
				release(base, len);
				base = -error;
			}
		}
	}
	bufs_ops.fsw_close(file);
	return base;
}
