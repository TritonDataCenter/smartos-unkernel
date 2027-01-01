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
