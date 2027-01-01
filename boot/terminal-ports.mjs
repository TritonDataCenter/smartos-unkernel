import {complete} from './complete.mjs';

// A worker owns a single kernel. Each extra terminal has its own input
// promise, stop button target and timer. The main console also owns boot
// diagnostics and remains available while a second shell starts.
export function terminalPorts(runtime, beginPreview, finishPreview) {
    const ports = new Map();

    async function open(pty) {
        const send = data => postMessage({...data, pty});
        if (!runtime.terminals || ports.has(pty)) return;
        let pending, wake;
        const port = {
            readLine(output) {
                finishPreview(pty);
                if (runtime.disk) postMessage({diskUsed: runtime.disk.storedBytes});
                pending = Promise.withResolvers();
                send({target: 'output', text: output, output, waiting: true});
                return pending.promise;
            },
            onPause(ns, output) {
                send({live: true, output});
                return new Promise(resolve => {
                    const timer = setTimeout(() => { wake = undefined; resolve(0); },
                        Math.min(0x7fffffff, Math.ceil(Number(ns) / 1e6)));
                    wake = () => { clearTimeout(timer); wake = undefined; resolve(1); };
                });
            },
            onPromptOutput: text => send({target: 'output', text}),
            async commandProgress(instructions, output, transferred) {
                send({instructions, transferred, live: port.canStop, output});
                await new Promise(resolve => setTimeout(resolve, 0));
            },
            cancel() {
                pending?.resolve(null);
                wake?.();
            },
            async receive({line, preview, completion, interrupt}) {
                if (interrupt && port.canStop && !pending) {
                    port.interrupted = interrupt === 'suspend' ? 'suspend' : true;
                    wake?.();
                }
                if (!pending) return;
                if (completion) {
                    const result = await runtime.terminals.inspect(pty,
                        sys => complete(sys, completion.prefix));
                    if (result) send({completion: {id: completion.id, ...result}});
                } else if (typeof line === 'string') {
                    beginPreview(pty, preview, port);
                    pending.resolve(line);
                    pending = undefined;
                }
            }
        };
        ports.set(pty, port);
        try {
            const result = await runtime.terminals.open(pty, port);
            send({closed: true, error: result && result.exitCode == null ? 'Terminal stopped' : undefined});
        } catch (error) {
            send({closed: true, error: error.message});
        } finally {
            finishPreview(pty);
            ports.delete(pty);
        }
    }

    return ({pty = 0, action, rows, cols, ...data}) => {
        if (action === 'open') return open(pty);
        if (action === 'close') return runtime.terminals?.close(pty);
        if (action === 'resize')
            return runtime.terminals?.inspect(pty, sys => sys.resizeTerminal(pty, rows, cols));
        return ports.get(pty)?.receive(data);
    };
}
