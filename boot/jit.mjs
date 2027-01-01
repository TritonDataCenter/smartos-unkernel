// Each process needs its own table, memory and compiled blocks. The host
// is attached before kw_cpu_init or a child's kw_host_reset probes it.
function instantiate(cpu, JitHost) {
    const host = new JitHost({memory: () => vm.memory, memory64: () => false});
    const {exports: vm} = new WebAssembly.Instance(cpu, {unkernel: host.imports()});
    host.attach(vm);
    return {...vm, jit: host.stats};
}

export async function cpuFactory(native, compile) {
    if (native) {
        try {
            const [cpu, {JitHost}] = await Promise.all([
                compile('cpu-jit32'), import('../unkernel/core/jit.mjs')
            ]);
            return () => instantiate(cpu, JitHost);
        } catch (error) {
            console.warn('Cannot load kwemu JIT, using the interpreter', error);
        }
    }
    const cpu = await compile('cpu');
    return () => new WebAssembly.Instance(cpu).exports;
}
