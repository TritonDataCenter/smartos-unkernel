/* Single address-space harness. One fresh wasm instance per exec. */
#include <kw_emu.h>
#include "boot/limits.h"

_Static_assert(KW_ABI_VERSION == 10, "check kwemu event and register layout");
#define EXPORT(name) __attribute__((export_name(#name)))
#define PAGE 4096
#define NPAGES (288 * 256)
#define PTE_PA(pte) (((pte) >> 10) << 12)
#define PTE(ppn) (((uint64_t)(ppn) << 10) | 1)

static _Alignas(64) uint8_t storage[KW_CPU_SIZE];
static struct kw_cpu *const cpu = (struct kw_cpu *)storage;
static struct kw_x64_regs regs;
static _Alignas(PAGE) uint64_t ram[NPAGES][PAGE / 8];
static unsigned next = 2; /* Reserve frame zero and the root table. */

/* Recycle leaf frames below the high-water mark. Fork skips only
 * untouched RAM, preserving the free list stored inside released pages. */
static unsigned free_frame;
static unsigned mapped_pages;
static uint8_t zero_on_fork[NPAGES];

static unsigned
alloc_frame(void)
{
	if (!free_frame)
		return next < NPAGES ? next++ : 0;
	unsigned frame = free_frame;
	free_frame = ram[frame][0];
	__builtin_memset(ram[frame], 0, PAGE);
	return frame;
}

EXPORT(mappedPages) unsigned mapped(void) { return mapped_pages; }
EXPORT(unusedStart) uintptr_t unused_start(void) { return (uintptr_t)(ram + next); }
EXPORT(unusedEnd) uintptr_t unused_end(void) { return (uintptr_t)(ram + NPAGES); }

/* Sv48 layout used by kwemu on both ISAs. Return zero on failure.
 * Tables are never user-mapped. Leaf permissions are ELF PF_R/W/X. */
static uint64_t *
walk(uint64_t va, unsigned flags)
{
	if (va >= (1ULL << 48))
		return 0;
	uint64_t *table = ram[1];
	for (int shift = 39; shift >= 12; shift -= 9) {
		uint64_t *pte = &table[(va >> shift) & 511];
		if (!*pte) {
			unsigned frame = flags ? alloc_frame() : 0;
			if (!frame)
				return 0;
			*pte = PTE(frame);
			if (shift == 12) {
				mapped_pages++;
				*pte |= 0xd0 | ((flags & 4) >> 1) |
				    ((flags & 2) << 1) | ((flags & 1) << 3);
			}
		} else if (shift == 12 && flags) {
			return 0;
		}
		if (shift == 12)
			return pte;
		table = ram[*pte >> 10];
	}
	return 0;
}

EXPORT(map) uintptr_t
map(uint64_t va, unsigned flags)
{
	if ((va & (PAGE - 1)) || !va || flags > 7 || !(flags & 4))
		return 0;
	uint64_t *pte = walk(va, flags);
	return pte ? (uintptr_t)ram + PTE_PA(*pte) : 0;
}

EXPORT(start) int
start(uint64_t entry, uint64_t sp, unsigned bits)
{
	if ((bits != 32 && bits != 64) || cpu->phys_base)
		return 0;
	kw_cpu_init(cpu, sizeof (storage));
	cpu->phys_base = (uintptr_t)ram;
	kw_set_pgd(cpu, PAGE);
	regs.rip = entry;
	regs.gpr[4] = sp;
	regs.rflags = 0x202;
	regs.mxcsr = 0x1f80;
	regs.fpu_cw = 0x37f;
	regs.fpu_tw = 0xffff; /* All eight x87 registers start empty. */
	regs.xcr0 = 3;
	/* kwemu's flat user descriptors, indexed ES, CS, SS, DS. */
	for (unsigned i = 0; i < 4; i++) {
		uint16_t sel = i == 1 ? (bits == 32 ? 0x23 : 0x33) : 0x2b;
		if (kw_x64_load_segment(&regs, i, sel))
			return 0;
	}
	return 1;
}

static int
fetch(uint64_t va)
{
	uint64_t *pte = walk(va, 0);
	if (!pte || !(*pte & 8))
		return -1;
	return ((uint8_t *)ram)[PTE_PA(*pte) + (va & (PAGE - 1))];
}

enum { SYSCALL_ILLUMOS = 0x100, FASTTRAP_ILLUMOS };

/* kwemu reports software interrupts other than int3/int80 as #GP.
 * Only consume matching instructions. Preserve all other event PCs. */
static unsigned
run_on(struct kw_cpu *core, struct kw_x64_regs *state, unsigned budget)
{
	if (!core->phys_base)
		return KW_EV_ILLEGAL;
	core->budget = budget;
	unsigned event = kw_x64_run(core, state);
	if (event == KW_EV_SYSCALL && (core->ev.insn == KW_SYSCALL_64 ||
	    core->ev.insn == KW_SYSCALL_SYSENTER ||
	    core->ev.insn == KW_SYSCALL_COMPAT))
		return SYSCALL_ILLUMOS;
	if (event != KW_EV_GPF || core->ev.insn != 0 || fetch(state->rip) != 0xcd)
		return event;
	int vector = fetch(state->rip + 1);
	if (vector != 0xd2 && !(vector == 0x91 && state->is_compat))
		return event;
	state->rip += 2;
	return vector == 0xd2 ? FASTTRAP_ILLUMOS : SYSCALL_ILLUMOS;
}

EXPORT(run) unsigned
run(unsigned budget)
{
	return run_on(cpu, &regs, budget);
}

EXPORT(pc) uint64_t pc(void) { return regs.rip; }
EXPORT(ax) uint64_t ax(void) { return regs.gpr[0]; }
EXPORT(fault) uint64_t fault(void) { return cpu->ev.addr; }
EXPORT(count) uint64_t count(void) { return cpu->icount; }

/* T_GETHRESTIME returns seconds and nanoseconds in eax and edx. */
EXPORT(realtime) void
realtime(uint32_t seconds, uint32_t nanoseconds)
{
	regs.gpr[0] = seconds;
	regs.gpr[2] = nanoseconds;
}

EXPORT(pair32) void
pair32(uint64_t values)
{
	regs.gpr[0] = (uint32_t)values;
	regs.gpr[2] = values >> 32;
	regs.rflags &= ~1ULL;
}

/* User memory belongs to kwemu. Never treat a guest VA as a wasm pointer. */
EXPORT(store) int
store(uint32_t va, uint32_t value)
{
	uint64_t *pte = walk(va, 0);
	if (!pte || !(*pte & 4))
		return -1;
	uintptr_t ptr = (uintptr_t)ram + PTE_PA(*pte) + (va & (PAGE - 1));
	*(uint8_t *)ptr = value;
	if ((*pte & 8) && cpu->phys_base)
		kw_x64_code_written(cpu, ptr, 1);
	return 0;
}

EXPORT(load8) int
load8(uint32_t va)
{
	uint64_t *pte = walk(va, 0);
	if (!pte || !(*pte & 2))
		return -1;
	return ((uint8_t *)ram)[PTE_PA(*pte) + (va & (PAGE - 1))];
}

/* Copy only through translated user mappings, including across pages. */
EXPORT(uucopy) int
uucopy(uint32_t src, uint32_t dst, uint32_t len)
{
	if ((uint64_t)src + len > (1ULL << 32) || (uint64_t)dst + len > (1ULL << 32))
		return -14;
	int reverse = dst > src && dst - src < len;
	for (uint32_t i = 0; i < len; i++) {
		uint32_t off = reverse ? len - 1 - i : i;
		int byte = load8(src + off);
		if (byte < 0 || store(dst + off, byte))
			return -14;
	}
	return 0;
}

EXPORT(bits) unsigned bits(void) { return regs.is_compat ? 32 : 64; }

/* amd64 SYSCALL uses r10 for the fourth argument (rcx holds the PC). */
EXPORT(arg64) uint64_t
arg64(unsigned index)
{
	static const unsigned arg[] = {7, 6, 2, 10, 8, 9};
	return index < 6 ? regs.gpr[arg[index]] : UINT64_MAX;
}

EXPORT(result64) void
result64(int64_t n)
{
	regs.gpr[0] = n < 0 ? 0 - (uint64_t)n : (uint64_t)n;
	regs.rflags = (regs.rflags & ~1ULL) | (n < 0);
}

EXPORT(private64) int
private64(unsigned which, uint64_t addr)
{
	if (regs.is_compat || addr > UINT32_MAX || which > 1)
		return -22;
	if (which == 0)
		regs.fs_base = addr;
	else
		regs.gs_base = addr;
	return 0;
}

/* i386 stack arguments begin after the return address. */
EXPORT(arg32) int64_t
arg32(unsigned index)
{
	if (index >= 8 || !regs.is_compat)
		return -1;
	uint64_t addr = regs.gpr[4] + (index + 1) * 4;
	if (addr > 0xfffffffc)
		return -1;
	uint32_t word = 0;
	for (unsigned i = 0; i < 4; i++, addr++) {
		int byte = load8((uint32_t)addr);
		if (byte < 0)
			return -1;
		word |= (uint32_t)byte << (i * 8);
	}
	return word;
}

/* The query wrapper returns negative errno on failure. */
EXPORT(result32) void
result32(int32_t value)
{
	regs.gpr[0] = value < 0 ? -(uint32_t)value : (uint32_t)value;
	regs.rflags = (regs.rflags & ~1ULL) | (value < 0);
}

/* All mapped pages are resident. No page-in is needed for MADV_WILLNEED. */
EXPORT(resident) int
resident(uint32_t va, uint32_t len)
{
	uint64_t end = (uint64_t)va + len;
	if ((va & (PAGE - 1)) || !len || end > (1ULL << 32))
		return 0;
	for (uint64_t p = va; p < end; p += PAGE)
		if (!walk(p, 0))
			return 0;
	return 1;
}

/* The fork snapshot copies the bitmap too, so the same rule holds
 * when the child forks again. Frame recycling clears the mark. */
EXPORT(inheritZero) int
inherit_zero(uint32_t addr, uint32_t len)
{
	if ((addr & (PAGE - 1)) || !len)
		return -22;
	if (!resident(addr, len))
		return -12;
	for (uint64_t va = addr; va < (uint64_t)addr + len; va += PAGE)
		zero_on_fork[*walk(va, 0) >> 10] = 1;
	return 0;
}

EXPORT(afterFork) void
after_fork(void)
{
	/* Fork copied kwemu's memory but the new instance has fresh table
	 * slots. Drop translations that belonged to the parent's instance. */
	if (cpu->phys_base)
		kw_host_reset(cpu);
	for (unsigned i = 2; i < next; i++)
		if (zero_on_fork[i])
			__builtin_memset(ram[i], 0, PAGE);
}

/* kwemu reserves descriptors 12..14 for TLS. Install the i386 descriptor
 * there, then present illumos's selector number to user-mode code. */
EXPORT(private32) int
private32(unsigned which, uint32_t base)
{
	if (!regs.is_compat || which > 1)
		return -48;
	regs.tls_base[which] = base;
	regs.tls_limit[which] = 0xfffff;
	regs.tls_flags[which] = 0x80000011; /* present, 32-bit, pages, read/write */
	if (kw_x64_load_segment(&regs, 4 + which, ((12 + which) << 3) | 3))
		return -48;
	uint16_t sel = ((55 + which) << 3) | 3;
	if (which)
		regs.gs = sel;
	else
		regs.fs = sel;
	return sel;
}

/* Snapshot GPRs in the order of illumos intel/sys/regset.h. */
EXPORT(reg32) uint32_t
reg32(unsigned i)
{
	static const uint8_t gpr[] = {7, 6, 5, 4, 3, 2, 1, 0};
	if (i >= 4 && i < 12)
		return regs.gpr[gpr[i - 4]];
	switch (i) {
	case 0: return regs.gs;
	case 1: return regs.fs;
	case 2: return regs.es;
	case 3: return regs.ds;
	case 14: return regs.rip;
	case 15: return regs.cs;
	case 16: return regs.rflags;
	case 17: return regs.gpr[4];
	case 18: return regs.ss;
	default: return 0;
	}
}

/* SI86FPSTART uses the low byte of fp_kind (FP_387) plus a separate
 * SSE result. kwemu keeps both control words in the execution state. */
EXPORT(fpstart) int
fpstart(uint32_t addr, uint32_t cw, uint32_t mxcsr)
{
	if (addr > 0xfffffffc)
		return -14;
	for (unsigned i = 0; i < 4; i++)
		if (store(addr + i, i == 0 ? 3 : 0))
			return -14;
	regs.fpu_cw = (uint16_t)cw;
	regs.mxcsr = mxcsr & 0xffff;
	return 1;
}

/* munmap tolerates holes and rounds the last page up. */
EXPORT(unmap32) int
unmap32(uint32_t addr, uint32_t len)
{
	uint64_t end = (uint64_t)addr + len;
	if ((addr & (PAGE - 1)) || !len || end > (1ULL << 32))
		return -22;
	for (uint64_t va = addr; va < end; va += PAGE) {
		uint64_t *pte = walk(va, 0);
		if (!pte)
			continue;
		unsigned frame = *pte >> 10;
		*pte = 0;
		mapped_pages--;
		zero_on_fork[frame] = 0;
		ram[frame][0] = free_frame;
		free_frame = frame;
	}
	if (cpu->phys_base)
		kw_flush_tlb_all(cpu);
	return 0;
}

/* mprotect uses illumos PROT_READ/WRITE/EXEC in Sv48 permission order. */
EXPORT(protect32) int
protect32(uint32_t addr, uint32_t len, unsigned prot)
{
	if ((addr & (PAGE - 1)) || !len || prot > 7 || (prot && !(prot & 1)))
		return -22;
	if (!resident(addr, len))
		return -12;
	uint64_t end = (uint64_t)addr + len;
	for (uint64_t va = addr; va < end; va += PAGE) {
		uint64_t *pte = walk(va, 0);
		/* An Sv48 entry without R/W/X must not look like a page table.
		 * Keep its frame for a later mprotect or munmap. */
		*pte = (*pte & ~15ULL) | (prot ? 1 | (prot << 1) : 0);
	}
	if (cpu->phys_base)
		kw_flush_tlb_all(cpu);
	return 0;
}

/* Preserve SIMD and TLS state outside the integer signal frame. */
static struct kw_x64_regs interrupted;

EXPORT(signal32) void
signal32(uint32_t pc, uint32_t sp)
{
	interrupted = regs;
	regs.rip = pc;
	regs.gpr[4] = sp;
	regs.rflags = 0x202;
}

static void
set_gprs(uint32_t pc, uint32_t sp, uint32_t flags, uint32_t di, uint32_t si,
    uint32_t bp, uint32_t bx, uint32_t dx, uint32_t cx, uint32_t ax)
{
	regs.rip = pc;
	regs.rflags = (flags & 0xcd5) | 0x202;
	regs.gpr[7] = di;
	regs.gpr[6] = si;
	regs.gpr[5] = bp;
	regs.gpr[4] = sp;
	regs.gpr[3] = bx;
	regs.gpr[2] = dx;
	regs.gpr[1] = cx;
	regs.gpr[0] = ax;
}

/* libc resumes just past int 0x91 with a door_results32 on its stack. */
EXPORT(doorFrame) void
door_frame(uint32_t sp)
{
	regs.gpr[4] = sp;
	result32(0);
}

EXPORT(resume32) void
resume32(uint32_t pc, uint32_t sp, uint32_t flags, uint32_t di, uint32_t si,
    uint32_t bp, uint32_t bx, uint32_t dx, uint32_t cx, uint32_t ax, int signal)
{
	if (signal)
		regs = interrupted;
	set_gprs(pc, sp, flags, di, si, bp, bx, dx, cx, ax);
}

static struct kw_x64_regs saved[NLWP_BOOT], frames[NLWP_BOOT];

EXPORT(initLwp) void
init_lwp(unsigned id, uint32_t tls, uint32_t pc, uint32_t sp, uint32_t flags,
    uint32_t di, uint32_t si, uint32_t bp, uint32_t bx, uint32_t dx, uint32_t cx, uint32_t ax)
{
	if (!id || id > NLWP_BOOT)
		__builtin_trap();
	struct kw_x64_regs old = regs;
	set_gprs(pc, sp, flags, di, si, bp, bx, dx, cx, ax);
	if (private32(1, tls) < 0)
		__builtin_trap();
	frames[id - 1] = (struct kw_x64_regs){0};
	saved[id - 1] = regs;
	regs = old;
}

/* Native gregs from illumos intel/sys/regset.h. */
static uint64_t context64[28];

EXPORT(lwpContext64) uintptr_t
lwp_context64(void)
{
	return (uintptr_t)context64;
}

static const unsigned gpr64[] = {
	14, 13, 12, 11, 20, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0
};

EXPORT(capture64) void
capture64(void)
{
	for (unsigned i = 0; i < 16; i++)
		context64[gpr64[i]] = regs.gpr[i];
	context64[15] = context64[16] = 0;
	context64[17] = regs.rip;
	context64[18] = regs.cs;
	context64[19] = regs.rflags;
	context64[21] = regs.ss;
	context64[22] = regs.fs;
	context64[23] = regs.gs;
	context64[24] = regs.es;
	context64[25] = regs.ds;
	context64[26] = regs.fs_base;
	context64[27] = regs.gs_base;
}

static void
load_native(struct kw_x64_regs *r)
{
	for (unsigned i = 0; i < 16; i++)
		r->gpr[i] = context64[gpr64[i]];
	r->rip = context64[17];
	r->rflags = (context64[19] & 0xcd5) | 0x202;
	r->fs_base = context64[26];
	r->gs_base = context64[27];
}

EXPORT(signal64) void
signal64(int enter)
{
	if (enter)
		interrupted = regs;
	else
		regs = interrupted;
	load_native(&regs);
}

EXPORT(initLwp64) void
init_lwp64(unsigned id)
{
	if (!id || id > NLWP_BOOT || regs.is_compat)
		__builtin_trap();
	struct kw_x64_regs *r = &saved[id - 1];
	*r = regs;
	load_native(r);
	frames[id - 1] = (struct kw_x64_regs){0};
}

EXPORT(switchLwp) void
switch_lwp(unsigned from, unsigned to)
{
	if (!from || from > NLWP_BOOT || !to || to > NLWP_BOOT)
		__builtin_trap();
	saved[from - 1] = regs;
	frames[from - 1] = interrupted;
	regs = saved[to - 1];
	interrupted = frames[to - 1];
}

#ifdef SMARTOS_SMP
#include "boot/secondary.h"
#endif
