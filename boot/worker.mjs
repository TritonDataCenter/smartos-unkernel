import {start, formatBoot} from './start.mjs';
import {guest, describe} from '../exec.mjs';

const compile = name => WebAssembly.compileStreaming(fetch('../' + name + '.wasm'));

function disk(file) {
    const reader = new FileReaderSync();
    return (offset, dst) => {
        const bytes = reader.readAsArrayBuffer(file.slice(offset, offset + dst.length));
        dst.set(new Uint8Array(bytes));
        return bytes.byteLength;
    };
}

self.onmessage = async ({data: file}) => {
    let target = 'boot';
    try {
        const module = await compile('boot');
        const runtime = file && guest(await compile('cpu'));
        const {events, result} = await start(module, 16, file && disk(file), {guest: runtime});
        postMessage({target, text: formatBoot(events), done: !file});
        if (!file) return;
        target = 'trace';
        postMessage({target, text: describe({...result, output: ''}), output: result.output, done: true});
    } catch (error) {
        const message = file && target === 'boot' && error instanceof WebAssembly.RuntimeError
            ? 'Kernel trap while starting with this archive. Check for an unpacked UFS1 image.'
            : error.message;
        postMessage({target, text: 'Stopped · ' + message, done: true, failed: true});
    }
};
