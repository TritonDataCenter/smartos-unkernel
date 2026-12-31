import {closeSync, openSync, readFileSync, readSync} from 'node:fs';
import {start, formatBoot} from './start.mjs';

import {guest, describe} from '../exec.mjs';

const module = new WebAssembly.Module(readFileSync('build/boot.wasm'));
const fd = process.env.PI ? openSync(process.env.PI, 'r') : undefined;
try {
    const read = fd === undefined ? undefined :
        (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
    const cpu = read && new WebAssembly.Module(readFileSync('build/cpu.wasm'));
    const {events, result} = await start(module, 16, read, {guest: cpu && guest(cpu)});
    console.log(formatBoot(events));
    if (result) {
        console.log(describe(result));
        console.log('Stack words', result.args.map(n => '0x' + n.toString(16)).join(' '));
    }
} finally {
    if (fd !== undefined) closeSync(fd);
}
