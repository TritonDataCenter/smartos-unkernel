/* CPU 0 owns the page tables and the kernel. During a user quantum the
 * second worker owns only its CPU, stack and one inactive LWP register set.
 * Both workers return before the next kernel operation. */
static _Alignas(64) uint8_t peer_storage[KW_CPU_SIZE];
static _Alignas(16) uint8_t peer_stack[1024 * 1024];

EXPORT(peerStack) uintptr_t
peer_stack_top(void)
{
	return (uintptr_t)(peer_stack + sizeof (peer_stack));
}

EXPORT(runPeer) uint64_t
run_peer(unsigned id, unsigned budget)
{
	if (!id || id > NLWP_BOOT || !cpu->phys_base)
		__builtin_trap();
	struct kw_cpu *other = (struct kw_cpu *)peer_storage;
	if (!other->phys_base) {
		kw_cpu_init(other, sizeof (peer_storage));
		other->phys_base = (uintptr_t)ram;
		kw_set_pgd(other, PAGE);
	}
	/* Mappings and permissions can change between quanta. */
	kw_flush_tlb_all(other);
	uint64_t before = other->icount;
	unsigned event = run_on(other, &saved[id - 1], budget);
	return ((other->icount - before) << 32) | event;
}
