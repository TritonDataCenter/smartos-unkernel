import {start, formatBoot} from './start.mjs';
import {probeFiles, describe} from '../exec.mjs';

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
        const {events, files} = await start(module, 16, file && disk(file));
        postMessage({target, text: formatBoot(events), done: !file});
        if (!file) return;
        target = 'trace';
        const [cpu, kernel] = await Promise.all([compile('cpu'), compile('kernel')]);
        const result = await probeFiles(cpu, path => files.get(path), kernel);
        postMessage({target, text: describe(result), done: true});
    } catch (error) {
        const message = file && target === 'boot' && error instanceof WebAssembly.RuntimeError
            ? 'Kernel trap while starting with this archive. Check for an unpacked UFS1 image.'
            : error.message;
        postMessage({target, text: 'Stopped · ' + message, done: true, failed: true});
    }
};
