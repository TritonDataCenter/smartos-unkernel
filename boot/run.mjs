import {closeSync, openSync, readFileSync, readSync} from 'node:fs';
import {start, formatBoot} from './start.mjs';

import {guest, describe} from '../exec.mjs';

const module = new WebAssembly.Module(readFileSync('build/boot.wasm'));
const argv = process.argv.slice(2);
if (argv.length && !process.env.PI) throw Error('Guest programs require PI');
const fd = process.env.PI ? openSync(process.env.PI, 'r') : undefined;
try {
    const read = fd === undefined ? undefined :
        (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
    const cpu = read && new WebAssembly.Module(readFileSync('build/cpu.wasm'));
    const runtime = cpu && guest(cpu, undefined, argv.length ? argv : undefined);
    const {events, result} = await start(module, undefined, read, {guest: runtime});
    if (argv.length && result.exitCode != null) {
        process.stdout.write(result.output);
        process.exitCode = result.exitCode;
    } else {
        console.log(formatBoot(events, runtime?.program));
        if (result) {
            console.log(describe(result));
            console.log('Stack words', result.args.map(n => '0x' + n.toString(16)).join(' '));
        }
        if (argv.length) process.exitCode = 125;
    }
} finally {
    if (fd !== undefined) closeSync(fd);
}
