// The parent owns scheduling. No kernel or device imports on this worker.
export function peerHandler() {
    let vm;
    return ({module, memory, stack, id, budget, reply}) => {
        try {
            if (memory) {
                vm = new WebAssembly.Instance(module, {env: {memory}}).exports;
                vm.__stack_pointer.value = stack;
            }
            const result = vm.runPeer(id, budget);
            Atomics.store(reply, 1, Number(result >> 32n));
            Atomics.store(reply, 0, Number(result & 0xffffffffn) + 1);
        } catch {
            Atomics.store(reply, 0, -1);
        }
        Atomics.notify(reply, 0);
    };
}

if (typeof self !== 'undefined') {
    const run = peerHandler();
    self.onmessage = ({data}) => run(data);
    self.postMessage('ready');
}
