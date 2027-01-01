import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readSync, readFileSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const boot = wasm('boot'), cpu = wasm('cpu');
const pi = {skip: !process.env.PI};

async function run(runtime, clock) {
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
        return await start(boot, 128, read, {guest: runtime, clock});
    } finally {
        closeSync(fd);
    }
}

function shell(commands) {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], () => commands.shift());
    runtime.mountUsr = true;
    return runtime;
}

test('timed jobs overlap, including a grandchild sleeping in an external binary', pi, async () => {
    let elapsed = 0;
    const clock = {now: () => elapsed, idle(ns) { elapsed += Number(ns) / 1e6; }};
    const runtime = shell(['(/usr/bin/sleep 2; print last) & (sleep 1; print first) & print parent; wait; print done', 'exit']);
    let started;
    const enter = runtime.enter;
    runtime.enter = (...args) => { started = elapsed; return enter(...args); };
    const {result} = await run(runtime, clock);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /\nparent\nfirst\nlast\ndone\n/);
    assert.equal(elapsed - started, 2000);
    assert.equal(runtime.kernel.wait32(7, 0, 0, 1), -10);
});

test('a CPU-bound job yields to its parent, then completes before wait returns', pi, async () => {
    const runtime = shell(['(i=0; while ((i++ < 500)); do :; done; print finished) & print parent; wait; print done', 'exit']);
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /\nparent\nfinished\ndone\n/);
});

test('background output arrives at a pending prompt without consuming the next line', pi, async () => {
    const input = Promise.withResolvers();
    const runtime = shell(['(sleep 0.01; print job-ready) &', input.promise, 'exit']);
    runtime.onPromptOutput = text => {
        if (text.endsWith('job-ready\n')) input.resolve('print next-line');
    };
    const timer = setTimeout(() => input.resolve('exit 1'), 5000);
    try {
        const {result} = await run(runtime);
        assert.equal(result.exitCode, 0, result.output);
        assert.deepEqual(result.failures, []);
        assert.match(result.output, /job-ready\nprint next-line\nnext-line\n/);
    } finally {
        clearTimeout(timer);
    }
});

test('the shell can kill a sleeping job and waitid returns CLD_KILLED', pi, async () => {
    const runtime = shell(['sleep 2 & kill -9 $!; wait $!; print killed=$?',
        '/usr/bin/sleep 2 & kill $!; wait $!; print terminated=$?', 'exit']);
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    // ksh93 reports 256 + the signal number for a signalled job.
    assert.match(result.output, /\nkilled=265\n/);
    assert.match(result.output, /\nterminated=271\n/);
    assert.equal(runtime.kernel.wait32(7, 0, 0, 1), -10);
});

test('nice lowers priority per process and children inherit the current value', pi, async () => {
    const {vm} = guest(cpu);
    await run({vm, enter(sys) {
        assert.equal(sys.adjustNice(0), 0);
        assert.equal(sys.adjustNice(-1), -1);
        assert.equal(sys.adjustNice(4), 4);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(sys.adjustNice(0), 4);
        assert.equal(sys.adjustNice(0x7fffffff), 19);
        sys.finishChild(-1);
        assert.equal(sys.adjustNice(0), 4);
    }});
});

test('ksh can stop, inspect and resume a whole pipeline with bg and fg', pi, async () => {
    let elapsed = 0;
    const clock = {now: () => elapsed, idle(ns) { elapsed += Number(ns) / 1e6; }};
    const runtime = shell(['/usr/bin/sleep 3 | /usr/bin/cat &',
        'kill -STOP %1; jobs -l', 'ps -eo pid,pgid,s,comm',
        'bg %1; print resumed=$?; jobs -l',
        'kill -STOP %1; fg %1; print done=$?', 'exit']);
    const {result} = await run(runtime, clock);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /Stopped \(SIGSTOP\)/);
    assert.match(result.output, /(\d+)\s+\1 T \/usr\/bin\/cat\n\s*\d+\s+\1 T \/usr\/bin\/sleep/);
    assert.match(result.output, /\nresumed=0\n.*Running/);
    assert.match(result.output, /\ndone=0\n/);
    assert.ok(elapsed >= 3000 && elapsed < 3100, elapsed);
    assert.equal(runtime.kernel.wait32(7, 0, 0, 1), -10);
});

test('a stopped job stays idle past its deadline and can still be killed', pi, async () => {
    let elapsed = 0;
    const clock = {now: () => elapsed, idle(ns) { elapsed += Number(ns) / 1e6; }};
    const runtime = shell(['/usr/bin/sleep 1 & p=$!; kill -TSTP $p',
        'sleep 2; jobs -l', 'kill -9 $p; wait $p; print killed=$?', 'exit']);
    const {result} = await run(runtime, clock);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /Stopped/);
    assert.match(result.output, /\nkilled=265\n/);
    assert.equal(runtime.kernel.wait32(7, 0, 0, 1), -10);
});

test('waitid consumes stop and continue events once without reaping a live job', pi, async () => {
    const {vm} = guest(cpu);
    const info = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 128);
    await run({vm, enter(sys) {
        const signal = (pid, sig) => sys.childSignal(pid, sig, 2);
        const wait = flags => {
            assert.equal(sys.wait32(2, 2, 4096, flags | 64), 0); // P_PGID, WNOHANG
            return [4, 12, 20].map(offset => info.getUint32(offset, true));
        };
        for (const pid of [2, 3]) {
            assert.equal(sys.fork32(0, 0), pid);
            assert.equal(sys.processInfo(39, 5, 0, 2), 0); // setpgid
            assert.equal(sys.yieldChild(), 0);
        }
        assert.equal(signal(2, 23), 0);
        assert.equal(sys.childStopped(2), 1);
        assert.deepEqual(wait(1), [0, 0, 0]);
        assert.deepEqual(wait(4 | 128), [5, 2, 23]); // WSTOPPED | WNOWAIT
        assert.deepEqual(wait(4), [5, 2, 23]);
        assert.equal(signal(2, 23), 0);
        assert.deepEqual(wait(4), [0, 0, 0]);
        assert.equal(signal(2, 25), 0);
        assert.equal(sys.childStopped(2), 0);
        assert.deepEqual(wait(8), [6, 2, 25]); // WCONTINUED
        assert.equal(signal(2, 25), 0);
        assert.deepEqual(wait(8), [0, 0, 0]);
        assert.equal(sys.resumeChild(2), 0);
        sys.finishChild(7);
        assert.deepEqual(wait(1), [1, 2, 7]);
        assert.equal(sys.fork32(0, 0), 4); // leader slot recycled
        assert.equal(sys.yieldChild(), 0);
        assert.equal(signal(4, 23), -3); // unrelated process
        assert.equal(sys.processInfo(39, 4, 3), 2);
        assert.equal(signal(3, 23), 0);
        assert.equal(signal(3, 15), 0); // pending until continued
        assert.equal(signal(3, 25), 15);
        assert.equal(sys.resumeChild(3), 0);
        sys.killChild(15);
        assert.deepEqual(wait(1), [2, 3, 15]);
        assert.equal(sys.resumeChild(4), 0);
        sys.finishChild(-1);
        assert.equal(sys.wait32(7, 0, 4096, 1), -10);
    }});
});

test('a guest ksh SIGUSR1 trap interrupts a sleep and sets its own exit status', pi, async () => {
    let elapsed = 0;
    const clock = {now: () => elapsed, idle(ns) { elapsed += Number(ns) / 1e6; }};
    const runtime = shell(['(trap "print caught; exit 42" USR1; sleep 30) & child=$!',
        'kill -USR1 "$child"; wait "$child"; print status=$?', 'exit']);
    const {result} = await run(runtime, clock);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /\ncaught\nstatus=42\n/);
    assert.ok(elapsed < 30000, elapsed);
    assert.equal(runtime.kernel.wait32(7, 0, 0, 1), -10);
});
