// Start every PATH executable in a fresh, offline, disposable guest.
// Arguments are passed as data. Never invoke a guest pathname on the host.
import {execFile} from 'node:child_process';
import {openSync, readSync, readFileSync} from 'node:fs';
import {fileURLToPath} from 'node:url';
import {promisify} from 'node:util';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';

const module = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const list = 'for p in /sbin/* /usr/bin/* /usr/sbin/*; do ' +
    'if [[ -f $p && -x $p ]]; then print -r -- "$p"; fi; done';

async function run(path) {
    const fd = openSync(process.env.PI, 'r');
    const argv = ['/sbin/sh', '-c', ...(path ? ['"$@" </dev/null', 'test', path] : [list])];
    const runtime = guest(module('cpu'), undefined, argv);
    runtime.mountUsr = true;
    const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
    const {result: r} = await start(module('boot'), 16, read, {guest:runtime});
    if (runtime.usrStatus) throw Error('Cannot mount /usr: ' + runtime.usrStatus);
    if (!path) {
        if (r.exitCode !== 0) throw Error('Enumeration failed');
        return r.output.trim().split('\n');
    }
    const stopped = r.failures[0];
    if (stopped) return {path, status:stopped.kind, code:stopped.code, recovered:r.exitCode != null,
        exec:r.execs.some(e => e.name === path), output:r.output.slice(0, 160)};
    const status = r.limit ?? (r.exitCode != null ? 'exit' :
        r.event === 256 ? 'syscall' : 'cpu');
    return {path, status, code:r.exitCode ?? (r.event === 256 ? r.eax : r.event),
        exec:r.execs.some(e => e.name === path), output:r.output.slice(0, 160)};
}

async function scan(queue) {
    while (queue.length) {
        const path = queue.shift();
        try {
            const {stdout} = await promisify(execFile)(process.execPath,
                [...process.execArgv, fileURLToPath(import.meta.url), '--one', path],
                {timeout:8000, killSignal:'SIGKILL'});
            console.log(JSON.stringify(JSON.parse(stdout)));
        } catch (e) {
            console.log(JSON.stringify({path, status:e.killed ? 'timeout' : 'error',
                message:e.message.slice(-180)}));
        }
    }
}
if (!process.env.PI) throw Error('Set PI to an unpacked SmartOS boot archive');
if (process.argv[2] === '--one') {
    console.log(JSON.stringify(await run(process.argv[3])));
} else {
    const queue = process.argv.length > 2 ? process.argv.slice(2) : await run();
    await Promise.all([scan(queue), scan(queue), scan(queue)]);
}
