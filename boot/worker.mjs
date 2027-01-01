import {stageFiles, exportFile} from './stage.mjs';
import {wisp} from '../wisp.mjs';
import {jsonBody} from '../desktop/guest-url.mjs';
import {start, formatBoot, cachedDisk} from './start.mjs';
import {complete} from './complete.mjs';
import {cpuFactory} from './jit.mjs';
import {nativeSupport} from './continuations.mjs';
import {terminalPorts} from './terminal-ports.mjs';
import {guest, describe} from '../exec.mjs';

const native = nativeSupport();
const suffix = native ? '.wasm' : '32.wasm';
const compile = name => WebAssembly.compileStreaming(fetch('../' + name + suffix));

function disk(file) {
    const reader = new FileReaderSync();
    return cachedDisk((offset, length) =>
        new Uint8Array(reader.readAsArrayBuffer(file.slice(offset, offset + length))));
}

let pending, runtime, wake, cpuMode, previewPort, previewPty, ports;

// The worker yields on guest sleeps and periodically in CPU-bound commands.
// Interrupt the suspended wait so Stop also works between monitor samples.
function pause(ns, output) {
    postMessage({live: true, output});
    return new Promise(resolve => {
        const timer = setTimeout(() => { wake = undefined; resolve(0); },
            Math.min(0x7fffffff, Math.ceil(Number(ns) / 1e6)));
        wake = () => {
            clearTimeout(timer);
            wake = undefined;
            resolve(1);
        };
    });
}
function beginPreview(pty, port, terminal = runtime) {
    if (Number.isInteger(port) && port > 0 && port <= 65535 && !previewPort) {
        runtime.kernel.previewStart(port);
        runtime.previewCommand = terminal;
        previewPort = port;
        previewPty = pty;
    }
}

// A direct request must find an existing guest listener. It never arms
// the next shell command. Wait for close, EOF or the response cap.
function requestPreview(port, target = '/', json) {
    if (!Number.isInteger(port) || port < 1 || port > 65535) return;
    const sys = runtime?.kernel;
    let rc = previewPort ? -16 : -146;
    if (sys && !previewPort) {
        if (typeof target !== 'string' || !/^\/[!-~]{0,2047}$/.test(target))
            return postMessage({preview: {port, size: -22}});
        const body = json === undefined ? undefined : jsonBody(json);
        if (json !== undefined && !body)
            return postMessage({preview: {port, size: -22}});
        const bytes = new Uint8Array(sys.memory.buffer, Number(sys.previewTarget()),
            target.length + (body?.length ?? 0));
        bytes.set(new TextEncoder().encode(target));
        if (body) bytes.set(body, target.length);
        rc = body ? sys.previewPost(port, target.length, body.length) : sys.previewGet(port, target.length);
    }
    if (rc) return postMessage({preview: {port, size: rc}});
    previewPort = port;
    previewPty = -1;
    runtime.previewLine?.wake();
    const deadline = performance.now() + 5000;
    function check() {
        if (sys.previewDone()) finishPreview(-1);
        else if (performance.now() >= deadline) finishPreview(-1, -145);
        else setTimeout(check, 25);
    }
    check();
}

function finishPreview(pty, error) {
    if (previewPort && previewPty === pty) {
        const sys = runtime.kernel, size = error ?? sys.previewSize();
        // Copy the bounded response before releasing the loopback client.
        const response = size > 0 ? new Uint8Array(sys.memory.buffer,
            Number(sys.previewBytes()), size).slice() : undefined;
        sys.previewStart(0);
        postMessage({preview: {port: previewPort, response, size}});
        previewPort = runtime.previewCommand = undefined;
    }
}

function readLine(output, events, program = '/sbin/sh') {
    finishPreview(0);
    if (runtime.disk) postMessage({diskUsed: runtime.disk.storedBytes});
    pending = Promise.withResolvers();
    postMessage({target: 'boot', text: formatBoot(events, program), output, waiting: true, bits: runtime.vm.bits(), cpuMode});
    return pending.promise;
}

async function offerDiagnostics(boot, events) {
    if (boot.event !== 256 || boot.limit || boot.exitCode != null ||
        !boot.servers.length || boot.servers.includes(boot.pid)) return;
    const maintenance = boot.eax === 3 &&
        boot.execs.some(e => e.pid === boot.pid && e.name === '/sbin/sulogin');
    const login = boot.eax === 183 && /login: \s*$/.test(boot.output) &&
        boot.execs.some(e => e.pid === boot.pid && e.name === '/usr/lib/saf/ttymon');
    const stop = boot.pollStop ? boot.pollStop + ' waiting on /dev/poll' :
        login ? 'Console login' : maintenance ? 'Maintenance' : 'PID ' + boot.pid + ' · syscall ' + boot.eax;
    pending = Promise.withResolvers();
    const inventory = boot.execs.some(e => e.name === '/usr/vm/sbin/vminfod' &&
        boot.waiters.includes(e.pid));
    // The console is a text transcript. Keep the stock issue banner
    // readable without interpreting guest escape sequences as markup.
    const output = login ? boot.output.replace(/\x1b\[[\d;]*m|\f/g, '') : boot.output;
    postMessage({target: 'trace', text: describe(boot), output, inspect: stop, inventory});
    if (await pending.promise === true) return output => readLine(output, events, boot.program);
}

// Copy the bounded, zero-PID terminated records before yielding the worker.
function processes(sys) {
    const base = Number(sys.processSnapshot());
    const view = new DataView(sys.memory.buffer, base);
    const decoder = new TextDecoder(), rows = [];
    for (let i = 0; view.getUint32(i, true); i += 40) {
        const word = offset => view.getUint32(i + offset, true);
        const bytes = new Uint8Array(view.buffer, base + i + 20, 20);
        const name = decoder.decode(bytes.subarray(0, bytes.indexOf(0)));
        rows.push([word(0), name, word(4), word(8), word(12), word(16)]);
    }
    return rows.sort((a, b) => a[0] - b[0]);
}

self.onmessage = async ({data}) => {
    if (data.monitor) return postMessage({processes: processes(runtime.kernel),
        stored: runtime.disk?.storedBytes});
    if (data.requestPreview !== undefined) return requestPreview(data.requestPreview, data.target, data.json);
    if (data.pty || data.action) return ports?.(data);
    const {file, shell, line, inspect, completion, preview, heap, interrupt, wispUrl, dataDisk, pair} = data;
    if (interrupt) {
        if (runtime?.canStop && !pending) {
            runtime.interrupted = interrupt === 'suspend' ? 'suspend' : true;
            wake?.();
        }
        return;
    }
    if (data.download) {
        const {id, name} = data.download;
        try {
            const read = sys => exportFile(sys, name);
            const blob = pending && runtime?.kernel && (runtime.terminals ?
                await runtime.terminals.inspect(0, read) : read(runtime.kernel));
            if (!blob) throw Error('Wait for the main shell prompt and try again.');
            postMessage({download: {id, name, blob}});
        } catch (error) {
            postMessage({download: {id, error: error.message}});
        }
        return;
    }
    if (completion) {
        if (pending && runtime?.kernel) {
            const {prefix, id} = completion;
            const result = runtime.terminals ?
                await runtime.terminals.inspect(0, sys => complete(sys, prefix)) : complete(runtime.kernel, prefix);
            if (result) postMessage({completion: {id, ...result}});
        }
        return;
    }
    if (pending) {
        if (typeof line === 'string') beginPreview(0, preview);
        pending.resolve(inspect ?? line);
        pending = undefined;
        return;
    }
    let target = 'boot', parallel;
    try {
        if (!native) postMessage({compat: true});
        if (pair && shell && file) {
            try {
                if (!native) throw Error('native WebAssembly support required');
                const {startPair} = await import('./smp.mjs');
                parallel = await startPair(compile);
                cpuMode = '2 x86 workers · experimental · 1 kernel CPU';
            } catch (error) {
                cpuMode = '1 x86 worker · ' + error.message;
            }
        }
        const [module, create] = await Promise.all([
            compile('boot'), file && (parallel?.create ?? cpuFactory(native, compile))
        ]);
        runtime = file && guest(create, undefined,
            shell ? ['/sbin/sh', '-i', '-p'] : undefined, shell ? readLine : undefined);
        if (runtime) {
            runtime.onPause = pause;
            runtime.onPromptOutput = text => postMessage({target: 'output', text});
            runtime.commandProgress = async (instructions, output, transferred) => {
                postMessage({instructions, transferred, live: runtime.canStop, output});
                await new Promise(resolve => setTimeout(resolve, 0));
            };
        }
        if (runtime && dataDisk) {
            try {
                const {openStorage} = await import('./storage.mjs');
                const recovery = typeof dataDisk === 'string' && dataDisk !== 'zfs' ? dataDisk : undefined;
                runtime.zvol = dataDisk === 'zfs' || recovery?.startsWith('smartos-copy-zfs-') === true;
                runtime.disk = await openStorage(error =>
                    postMessage({diskError: 'Disk write failed · ' + error.message}), runtime.zvol, recovery);
                postMessage({diskUsed: runtime.disk.storedBytes});
            } catch (error) {
                const reason = error.name === 'DiskInUseError' ? 'Disk open in another tab' :
                    'Disk unavailable · ' + error.message;
                postMessage({diskError: reason + '. Running without the data disk.'});
            }
        }
        if (runtime && wispUrl) {
            const status = network => postMessage({network});
            try {
                const relay = wisp(wispUrl, status);
                await relay.ready();
                runtime.network = relay;
                status('Wisp connected');
            } catch {
                status('Wisp unavailable');
            }
        }
        if (runtime && shell) {
            if (data.batch?.length) {
                runtime.prepare = async sys => {
                    await stageFiles(runtime.vm, sys, data.batch, heap);
                    data.batch = [];
                };
            }
            runtime.mountUsr = runtime.multi = true;
            ports = terminalPorts(runtime, beginPreview, finishPreview);
        }
        if (runtime && !shell) {
            runtime.diagnostics = offerDiagnostics;
            runtime.progress = (events, text) => {
                postMessage({target: 'boot', text: formatBoot(events, runtime.program)});
                postMessage({target: 'trace', text});
            };
        }
        const {events, result} = await start(module, heap, file && disk(file), {guest: runtime});
        postMessage({target, text: formatBoot(events, runtime?.program), done: !file});
        if (!file) return;
        target = 'trace';
        const last = result.shell ?? result;
        const text = (result.shell ? describe(result) + '\n\nDiagnostic shell\n' : '') +
            (runtime.usrStatus ? 'Could not mount /usr (errno ' + -runtime.usrStatus + ')\n' : '') +
            describe({...last, output: ''});
        const summary = text.split('\n').findLast(line =>
            /^(PID \d+ · |Exited with status |Instructions retired)/.test(line));
        postMessage({target, text, summary, exited: last.exitCode != null,
            output: last.output, done: true});
    } catch (error) {
        const message = file && target === 'boot' && error instanceof WebAssembly.RuntimeError
            ? 'Kernel trap while starting with this archive. Check for an unpacked UFS1 image.'
            : error.message;
        postMessage({target, text: 'Stopped · ' + message, done: true, failed: true});
    } finally {
        parallel?.close();
        runtime?.disk?.close();
        runtime?.network?.shutdown();
    }
};
