// One CPU, one boot thread and one worker. The kernel chooses who runs.
// JSPI retains their call frames while context.S saves the C stack pointers.
export function stacks() {
    if (!WebAssembly.Suspending || !WebAssembly.promising)
        throw Error('WebAssembly JSPI required. Use Chromium or Node 24 with --experimental-wasm-jspi.');
    const stopped = Symbol('worker stopped');
    let enter, parked, active = 0;

    async function launch() {
        try {
            await enter();
            throw Error('Kernel thread returned without stopping');
        } catch (error) {
            const boot = parked;
            parked = undefined;
            if (error === stopped) boot.resolve();
            else boot.reject(error);
        }
    }

    const park = new WebAssembly.Suspending((from, to, done) => {
        if (from !== active || to === from || to !== (parked?.id ?? 1))
            throw Error('Unexpected kernel thread handoff');
        active = to;
        if (done) {
            if (to !== 0) throw Error('Boot thread stopped during dispatch');
            throw stopped;
        }
        const next = parked;
        parked = {id: from, ...Promise.withResolvers()};
        if (next) next.resolve();
        else queueMicrotask(launch);
        return parked.promise;
    });

    return {
        park,
        async run(kernel, ...args) {
            enter = WebAssembly.promising(kernel.enterThread);
            await WebAssembly.promising(kernel.boot)(...args);
        }
    };
}
