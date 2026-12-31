import {start, formatBoot, cachedDisk} from './start.mjs';
import {guest, describe} from '../exec.mjs';

const compile = name => WebAssembly.compileStreaming(fetch('../' + name + '.wasm'));

function disk(file) {
    const reader = new FileReaderSync();
    return cachedDisk((offset, length) =>
        new Uint8Array(reader.readAsArrayBuffer(file.slice(offset, offset + length))));
}

let pending;
function readLine(output, events) {
    pending = Promise.withResolvers();
    postMessage({target: 'boot', text: formatBoot(events, '/sbin/sh'), output, waiting: true});
    return pending.promise;
}

self.onmessage = async ({data: {file, shell, line, heap = 16}}) => {
    if (pending) {
        pending.resolve(line);
        pending = undefined;
        return;
    }
    let target = 'boot';
    try {
        const module = await compile('boot');
        const runtime = file && guest(await compile('cpu'), undefined,
            shell ? ['/sbin/sh', '-i', '-p'] : undefined, shell ? readLine : undefined);
        if (runtime && !shell) {
            runtime.progress = (events, text) => {
                postMessage({target: 'boot', text: formatBoot(events, runtime.program)});
                postMessage({target: 'trace', text});
            };
        }
        const {events, result} = await start(module, heap, file && disk(file), {guest: runtime});
        postMessage({target, text: formatBoot(events, runtime?.program), done: !file});
        if (!file) return;
        target = 'trace';
        const text = describe({...result, output: ''});
        const maintenance = result.event === 256 && result.eax === 3 &&
            result.execs.some(e => e.pid === result.pid && e.name === '/sbin/sulogin');
        const summary = maintenance ? 'Boot stopped at the maintenance prompt. Login is unavailable.' :
            text.split('\n').findLast(line =>
            /^(PID \d+ · |Exited with status |Instructions retired)/.test(line));
        postMessage({target, text, summary, exited: result.exitCode != null,
            output: result.output, done: true});
    } catch (error) {
        const message = file && target === 'boot' && error instanceof WebAssembly.RuntimeError
            ? 'Kernel trap while starting with this archive. Check for an unpacked UFS1 image.'
            : error.message;
        postMessage({target, text: 'Stopped · ' + message, done: true, failed: true});
    }
};
