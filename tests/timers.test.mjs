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

test('one i386 relative timer per process with validated copyin, disarm and delete', pi, async () => {
    const {vm} = guest(cpu);
    const words = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    let ms = 0;
    const clock = {now: () => ms, async idle(ns) { ms += Number(ns) / 1e6; }};
    await run({vm, enter(sys) {
        const timer = sys.timerCall;
        assert.equal(sys.config(25), 1);
        assert.equal(timer(194, 3, 0, 8192), -14);
        words[0] = 99;
        assert.equal(timer(194, 3, 0, 4096), 0);
        assert.equal(words[0], 0);
        assert.equal(timer(194, 3, 0, 4096), -11);
        words.set([0, 0, 1, 1e9]);
        assert.equal(timer(196, 0, 0, 4096), -22);
        words[3] = 0;
        assert.equal(timer(196, 0, 0, 4096), 0);
        assert.equal(sys.timerArmed(), 1);
        ms += 250;
        assert.equal(timer(197, 0, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [0, 0, 0, 750000000]);
        assert.equal(timer(27, 0), 0);
        assert.equal(sys.timerArmed(), 1);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(timer(197, 0, 4112), -22);
        sys.finishChild(0);
        words[2] = 0;
        assert.equal(timer(196, 0, 0, 4096, 4112), 0);
        assert.equal(sys.timerArmed(), 0);
        assert.equal(timer(195, 0), 0);
        assert.equal(timer(195, 0), -22);
    }}, clock);
});

test('nanosleep yields to a runnable LWP without consuming its unpark permit', pi, async () => {
    const {vm} = guest(cpu);
    const words = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    let ms = 0;
    const clock = {now: () => ms, async idle(ns) { ms += Number(ns) / 1e6; }};
    await run({vm, enter(sys) {
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        words[9] = 56 * 8 + 3;
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        words.set([1, 0]);
        assert.equal(sys.sleepLwp(4096), 2);
        assert.equal(sys.unpark(1, 0), 0);
        ms += 999;
        assert.equal(sys.switchLwp(0), 0);
        ms++;
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.parkError(), 0);
        assert.equal(words[0], 1);
    }}, clock);
});

test('amd64 nanosleep validates both 64-bit fields and yields until its deadline', pi, async () => {
    const {vm} = guest(cpu);
    const words = new BigInt64Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 512);
    let ms = 0;
    const clock = {now: () => ms, async idle(ns) { ms += Number(ns) / 1e6; }};
    await run({vm, enter(sys) {
        sys.commitExec(64);
        words[0] = 4n; // UC_CPU, zeroed native context for this scheduler-only test
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        assert.equal(sys.sleepLwp(8184), -14);
        for (const pair of [[-1n, 0n], [1n << 32n, 0n], [0n, -1n], [0n, 1000000000n]]) {
            words.set(pair);
            assert.equal(sys.sleepLwp(4096), -22);
        }
        words.set([1n, 250000000n]);
        assert.equal(sys.sleepLwp(4096), 2);
        ms += 1249;
        assert.equal(sys.switchLwp(0), 0);
        ms++;
        assert.equal(sys.switchLwp(0), 1);
        assert.deepEqual([...words.slice(0, 2)], [1n, 250000000n]);
    }}, clock);
});

test('netstat warning thread sleeps without blocking its caller', pi, async () => {
    let ms = 0, slept = false;
    const runtime = guest(cpu, (event, call, args, vm) => {
        if (event === 256 && call === 199 && vm.bits() === 64) slept = true;
    }, ['/sbin/sh', '-c', 'netstat -rn; print finished']);
    runtime.mountUsr = true;
    const clock = {now: () => ms, async idle(ns) {
        ms += Number(ns) / 1e6;
        if (ms >= 2000) throw Error('netstat blocked the whole worker');
    }};
    const {result} = await run(runtime, clock);
    assert.ok(slept);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /finished\n/);
});
