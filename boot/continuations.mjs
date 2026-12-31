// The native build uses 64-bit tables and memory, plus JSPI in the worker.
// Probe both address types because some engines implement only memory64.
export function nativeSupport(wasm = WebAssembly) {
    return typeof wasm.Suspending === 'function' && typeof wasm.promising === 'function' &&
        wasm.validate(Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0,
            4, 5, 1, 0x70, 5, 1, 1, 5, 3, 1, 4, 1));
}

export const compatMaxMiB = 2048;

export function continuations(module) {
    if (WebAssembly.Module.exports(module).some(e => e.name === 'asyncify_get_state'))
        return asyncify();
    if (!WebAssembly.Suspending || !WebAssembly.promising)
        throw Error('The native build needs WebAssembly JSPI. Use the compatibility build or a current Chrome.');
    return {
        suspend: fn => new WebAssembly.Suspending(fn),
        promising: WebAssembly.promising
    };
}

// Binaryen saves wasm call frames separately from the C stacks in context.S.
// A parked kernel thread and a suspended guest can coexist with a syscall.
// Reserve private storage before boot_heap grows memory. Each invocation
// owns a page until it returns, including while a different thread runs.
function asyncify() {
    const free = [];
    let kernel, active;

    function setup(exports) {
        kernel = exports;
        const base = kernel.memory.grow(3);
        for (let i = 0; i < 3; i++) free.push((base + i) * 65536);
    }

    function suspend(fn) {
        return (...args) => {
            if (kernel.asyncify_get_state() === 2) {
                kernel.asyncify_stop_rewind();
                return active.value;
            }
            // Run host code only after unwinding. It can re-enter the kernel.
            active.pending = () => fn(...args);
            kernel.asyncify_start_unwind(active.ptr);
        };
    }

    const promising = fn => async (...args) => {
        if (!free.length) throw Error('Too many suspended kernel calls');
        const frame = {ptr: free.pop()};
        try {
            new Uint32Array(kernel.memory.buffer, frame.ptr, 2).set([frame.ptr + 8, frame.ptr + 65536]);
            for (;;) {
                active = frame;
                const result = fn(...args);
                if (!frame.pending) return result;
                kernel.asyncify_stop_unwind();
                const pending = frame.pending;
                frame.pending = undefined;
                frame.value = await pending();
                kernel.asyncify_start_rewind(frame.ptr);
            }
        } finally {
            free.push(frame.ptr);
        }
    };
    return {maxMiB: compatMaxMiB, setup, suspend, promising};
}
