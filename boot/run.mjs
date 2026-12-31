import {closeSync, openSync, readFileSync, readSync} from 'node:fs';
import {start, formatBoot} from './start.mjs';

const module = new WebAssembly.Module(readFileSync('build/boot.wasm'));
const fd = process.env.PI ? openSync(process.env.PI, 'r') : undefined;
try {
    const read = fd === undefined ? undefined :
        (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
    console.log(formatBoot((await start(module, 16, read)).events));
} finally {
    if (fd !== undefined) closeSync(fd);
}
