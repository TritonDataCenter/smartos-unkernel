// One CPU, one boot thread and one worker. The kernel chooses who runs.
// JSPI or Asyncify retains wasm frames. context.S saves the C stack pointers.
export function stacks({suspend, promising}) {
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

    const park = suspend((from, to, done) => {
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
            enter = promising(kernel.enterThread);
            await promising(kernel.boot)(...args);
        }
    };
}
