// A single helper is reused across processes. Each process has its own
// shared address space and pending traps. Only CPU 0 ever enters illumos.
export function parallelFactory(module, worker) {
    const reply = new Int32Array(new SharedArrayBuffer(8));
    let active;
    const stats = {quanta: 0, instructions: 0n};
    function create() {
        const pages = 5376n; // fixed 336 MiB, matches smp.mk
        const memory = new WebAssembly.Memory({address:'i64', shared:true, initial:pages, maximum:pages});
        const vm = new WebAssembly.Instance(module, {env:{memory}}).exports;
        const pending = new Map();
        let retired = 0n;
        function runPair(sys, budget) {
            const current = Number(sys.identity(164));
            if (pending.has(current)) {
                const event = pending.get(current);
                pending.delete(current);
                return event;
            }
            const id = sys.readyPeer();
            if (!id || pending.has(id)) return vm.run(budget);
            if (id === current) throw Error('Cannot schedule one thread twice');
            Atomics.store(reply, 0, 0);
            const attach = active === memory ? {} : {module, memory, stack: vm.peerStack()};
            worker.postMessage({...attach, id, budget, reply});
            active = memory;
            const event = vm.run(budget);
            // Rendezvous before either trap, so mappings, fork and exec
            // cannot race a running CPU. Never retry a partial quantum.
            while (Atomics.load(reply, 0) === 0) {
                if (Atomics.wait(reply, 0, 0, 10000) === 'timed-out')
                    throw Error('Second CPU timed out');
            }
            const trap = Atomics.load(reply, 0) - 1;
            if (trap < 0) throw Error('Second CPU stopped');
            if (trap) pending.set(id, trap);
            const count = BigInt(Atomics.load(reply, 1));
            retired += count;
            stats.instructions += count;
            stats.quanta++;
            return event;
        }
        return {...vm, runPair, count: () => vm.count() + retired};
    }
    return {create, stats, close: () => worker.terminate()};
}

export async function startPair(compile) {
    if (!self.crossOriginIsolated) throw Error('cross-origin isolation required');
    const module = await compile('cpu-smp');
    const worker = new Worker(new URL('./peer.mjs', import.meta.url), {type:'module'});
    try {
        await new Promise((resolve, reject) => {
            const timer = setTimeout(() => reject(Error('CPU startup timed out')), 5000);
            worker.onmessage = () => { clearTimeout(timer); resolve(); };
            worker.onerror = e => { e.preventDefault(); clearTimeout(timer); reject(Error('CPU worker unavailable')); };
        });
        return parallelFactory(module, worker);
    } catch (error) {
        worker.terminate();
        throw error;
    }
}
