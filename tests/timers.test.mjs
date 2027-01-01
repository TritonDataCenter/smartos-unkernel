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

test('i386 ITIMER_REAL disarm preserves independent timers and validates buffers', pi, async () => {
    const {vm} = guest(cpu);
    const words = new Int32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 12);
    await run({vm, enter(sys) {
        const timer = sys.timerCall;
        assert.equal(timer(157, 0, 8192), -14);
        assert.equal(timer(158, 0, 8192), -14);
        assert.equal(timer(158, 0, 0, 8192), -14);
        assert.equal(timer(158, 1, 4096), -48);
        assert.equal(timer(158, 4, 4096), -22);
        words.set([5, 0, 0, 1e6]);
        assert.equal(timer(158, 0, 4096), -22);
        words[3] = 10000;
        assert.equal(timer(158, 0, 4096), -48);
        words[3] = 0;
        assert.equal(timer(158, 0, 4096, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [0, 0, 0, 0]);
        assert.equal(timer(27, 0), 0);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(timer(157, 0, 4096), 0);
        assert.deepEqual([...words.slice(0, 4)], [0, 0, 0, 0]);
        sys.finishChild(0);
        assert.equal(timer(158, 0, 0, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [5, 0, 0, 0]);
        assert.equal(timer(194, 3, 0, 4128), 0);
        words.set([0, 0, 2, 0], 8);
        assert.equal(timer(196, 0, 0, 4128), 0);
        assert.equal(timer(158, 0, 4096, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [5, 0, 0, 0]);
        assert.equal(sys.timerArmed(), 1);
        assert.equal(timer(157, 0, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [0, 0, 0, 0]);
        words[1] = 1;
        assert.equal(timer(158, 0, 4096), 0);
        assert.equal(timer(157, 0, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [0, 10000, 0, 0]);
    }});
});

test('one-shot ITIMER_REAL tracks time independently of timer_delete and fork', pi, async () => {
    const {vm} = guest(cpu);
    const words = new Int32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 64);
    let ms = 0;
    await run({vm, enter(sys) {
        const timer = sys.timerCall;
        words[17] = 0x1234;
        assert.equal(sys.signalCall(98, 14, 4160, 0), 0);
        words.set([0, 0, 2, 0]);
        assert.equal(timer(158, 0, 4096), -48); // no detached child
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(sys.processInfo(39, 3), 2);
        assert.equal(timer(158, 0, 4096), 0);
        assert.equal(timer(194, 3, 0, 4128), 0);
        assert.equal(timer(195, 0), 0);
        ms += 250;
        assert.equal(timer(157, 0, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [0, 0, 1, 750000]);
        assert.equal(sys.fork32(0, 0), 3);
        assert.equal(timer(157, 0, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [0, 0, 0, 0]);
        sys.finishChild(0);
        words.set([0, 0, 0, 1]);
        assert.equal(timer(158, 0, 4096, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [0, 0, 1, 750000]);
        words[3] = 0;
        assert.equal(timer(158, 0, 4096, 4112), 0);
        assert.deepEqual([...words.slice(4, 8)], [0, 0, 0, 10000]);
        assert.equal(sys.parkAlarm(), 0n);
        assert.equal(sys.wait32(0, 3, 4352, 1), 0);
        sys.finishChild(0);
    }}, {now: () => ms, async idle(ns) { ms += Number(ns) / 1e6; }});
});

test('detached sendmail queue runner wakes on SIGALRM and re-arms pause', pi, async () => {
    let ms = 0, pauses = 0, advanced = false;
    const runtime = guest(cpu, (event, call) => {
        if (event !== 256) return;
        if (call === 29) pauses++;
        if (pauses && !advanced && runtime.daemonWaiters?.size &&
            Number(runtime.kernel.identity(20) & 0xffffffffn) === 1) {
            advanced = true;
            ms += 901000;
        }
    }, ['/sbin/sh', '-c', '/usr/lib/smtp/sendmail/sendmail -Ac -q15m; print launched; ps -ef']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, {now: () => ms, async idle(ns) { ms += Number(ns) / 1e6; }});
    assert.ok(advanced);
    // Pending SIGCLD, the actual pause and the new pause after SIGALRM.
    assert.equal(pauses, 3);
    assert.doesNotMatch(result.output, /<defunct>/);
    assert.equal(result.waiters.length, 1);
    assert.match(result.output, /launched\n/);
    assert.match(result.output, /smmsp\s+\d+\s+1\s+.*sendmail -Ac -q15m/);
    assert.deepEqual(result.failures, []);
    assert.equal(result.exitCode, 0);
});

test('sendmail address test queries load and disarms its interval timer during exit', pi, async () => {
    const calls = [];
    const runtime = guest(cpu, (_, call, args) => {
        if ((call === 207 && args[0] === 5) || (call === 158 && !args[0]))
            calls.push(call);
    }, ['/sbin/sh', '-c', '/usr/lib/smtp/sendmail/sendmail -bt </dev/null']);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.match(result.output, /ADDRESS TEST MODE/);
    assert.deepEqual(result.failures, []);
    assert.equal(result.exitCode, 0);
    assert.ok(calls.includes(207) && calls.includes(158));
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

test('times reports elapsed and user ticks across exec and reaped children', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    let ms = 0;
    const clock = {now: () => ms, async idle(ns) { ms += Number(ns) / 1e6; }};
    await run({vm, enter(sys) {
        function check(wide, self, children) {
            bytes.fill(0xff);
            assert.equal(sys.times(4096), BigInt(Math.floor(ms / 10)));
            const Type = wide ? BigInt64Array : Int32Array;
            const tms = new Type(bytes.buffer, bytes.byteOffset, 4);
            assert.deepEqual(Array.from(tms, Number), [self, 0, children, 0]);
            assert.equal(bytes[tms.byteLength], 0xff);
            assert.equal(sys.times(8192), -14n);
        }
        ms += 125;
        sys.userTime(25999999n);
        check(false, 2, 0);
        sys.commitExec(64);
        ms += 10;
        sys.userTime(4000001n);
        check(true, 3, 0);
        assert.equal(sys.fork32(0, 0), 2);
        check(true, 0, 0);
        ms += 50;
        sys.userTime(50000000n);
        assert.equal(sys.fork32(0, 0), 3);
        ms += 20;
        sys.userTime(20000000n);
        sys.finishChild(0);
        assert.equal(sys.wait32(0, 3, 4352, 1), 0);
        check(true, 5, 2);
        sys.finishChild(0);
        check(true, 3, 0);
        assert.equal(sys.wait32(0, 2, 4352, 129), 0); // WNOWAIT
        check(true, 3, 0);
        assert.equal(sys.wait32(0, 2, 4352, 1), 0);
        check(true, 3, 7);
        assert.equal(sys.wait32(0, 2, 4352, 1), -10);
        check(true, 3, 7);
    }}, clock);
});

test('both the amd64 shell time builtin and /usr/bin/time return to a working prompt', pi, async () => {
    const lines = ['time /usr/bin/true', '/usr/bin/time /usr/bin/true', 'print resumed', 'exit 0'];
    const modes = new Set();
    const runtime = guest(cpu, (event, call, args, vm) => {
        if (event === 256 && call === 43) modes.add(vm.bits());
    }, ['/sbin/sh', '-i', '-p'], () => lines.shift());
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.deepEqual(result.failures, []);
    assert.deepEqual([...modes].sort(), [32, 64]);
    for (const field of ['real', 'user', 'sys'])
        assert.equal(result.output.match(new RegExp('^' + field + '\\s+', 'gm'))?.length, 2, result.output);
    assert.match(result.output, /\nresumed\n/);
});
