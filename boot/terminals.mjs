// The kernel has one active CPU context. Switch consoles only when no
// kernel syscall or door invocation is in flight. All other processes
// retain their own descriptors, lwp, cwd and address space.
export class Terminals {
    #runtime;
    #launch;
    #ports = new Map();
    #gate = Promise.withResolvers();
    #release = this.#gate.resolve;
    #closing = false;

    constructor(runtime, launch) {
        this.#runtime = runtime;
        this.#launch = launch;
        this.#ports.set(0, runtime);
    }

    async #acquire() {
        const previous = this.#gate;
        this.#gate = Promise.withResolvers();
        const release = this.#gate.resolve;
        await previous.promise;
        this.#release = release;
    }

    #suspend(chain) {
        for (const pid of chain)
            if (this.#runtime.kernel.yieldChild()) throw Error('Cannot suspend PID ' + pid);
        this.#release();
    }

    #resume(port) {
        for (let i = port.chain.length - 1; i >= 0; i--) {
            const pid = port.chain[i];
            if (this.#runtime.kernel.resumeChild(pid)) throw Error('Cannot resume PID ' + pid);
        }
        this.#runtime.vm = port.savedVm;
        this.#runtime.control = port;
    }

    async wait(port, vm, parent, promise) {
        const chain = [];
        for (let p = parent; p; p = p.previous) chain.push(p.pid);
        if (port !== this.#runtime) chain.push(port.pid);
        port.chain = chain;
        port.savedVm = vm;
        this.#suspend(chain);
        try {
            return await promise;
        } finally {
            await this.#acquire();
            this.#resume(port);
            port.savedVm = port.chain = undefined;
        }
    }

    // Run a synchronous prompt action, such as completion, with the cwd
    // and descriptors belonging to the requester.
    async inspect(index, action) {
        await this.#acquire();
        const port = this.#ports.get(index);
        if (!port?.chain || port.closing) {
            this.#release();
            return;
        }
        this.#resume(port);
        try {
            return action(this.#runtime.kernel);
        } finally {
            this.#suspend(port.chain);
        }
    }

    open(index, port) {
        if (this.#closing || !Number.isInteger(index) || index < 1 || index > 3 ||
            this.#ports.has(index)) throw Error('Terminal unavailable');
        this.#ports.set(index, port);
        return port.done = this.#run(index, port);
    }

    async #run(index, port) {
        await this.#acquire();
        const runtime = this.#runtime;
        try {
            if (port.closing) return;
            runtime.vm = runtime.create();
            const pid = runtime.kernel.openTerminal(index);
            if (pid < 0) throw Error('Cannot start terminal (errno ' + -pid + ')');
            port.pid = pid;
            runtime.control = port;
            try {
                return await this.#launch(port, pid);
            } finally {
                runtime.kernel.finishChild(-1);
            }
        } finally {
            this.#ports.delete(index);
            this.#release();
        }
    }

    close(index) {
        const port = this.#ports.get(index);
        if (!port || !index) return;
        port.closing = true;
        port.cancel?.();
        return port.done;
    }

    async shutdown() {
        this.#closing = true;
        const vm = this.#runtime.vm;
        this.#release();
        await Promise.allSettled([...this.#ports.keys()].map(index => this.close(index)));
        this.#runtime.vm = vm;
        this.#runtime.control = undefined;
    }
}
