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

test('dropping permitted privileges also lowers the effective ceiling for this process', pi, async () => {
    const {vm} = guest(cpu);
    const words = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    await run({vm, enter(sys) {
        const effective = 0, permitted = 2, on = 0, off = 1, set = 2;
        const get = type => {
            assert.equal(sys.processInfo(82, 1, 0, type, 4160, 16), 0);
            return [...words.slice(16, 20)];
        };
        function change(op, type, mask) {
            words.set([mask, 0, 0, 0]);
            return sys.processInfo(82, 0, op, type, 4096, 16);
        }
        const initial = get(permitted);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(change(set, permitted, 3), 0);
        assert.deepEqual(get(effective), [3, 0, 0, 0]);
        assert.equal(change(off, effective, 1), 0);
        assert.deepEqual(get(effective), [2, 0, 0, 0]);
        assert.equal(change(on, effective, 1), 0);
        assert.equal(change(off, permitted, 2), 0);
        assert.deepEqual(get(effective), [1, 0, 0, 0]);
        assert.equal(change(set, effective, 2), -1);
        assert.equal(change(on, permitted, 2), -1);
        assert.equal(change(3, permitted, 0), -22);
        assert.equal(sys.processInfo(82, 0, off, permitted, 8192, 16), -14);
        assert.deepEqual(get(permitted), [1, 0, 0, 0]);
        sys.finishChild(0);
        assert.deepEqual(get(permitted), initial);
    }});
});

function clock(t) {
    let now = 0;
    t.mock.method(Date, 'now', () => 1_800_000_000_000 + now);
    return {
        now: () => now,
        advance(ms) { now += ms; },
        async idle(ns) { now += Number(ns) / 1e6; }
    };
}

test('utmpx exposes boot time then one interactive console with a real PID and timestamps', pi, async t => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.byteLength);
    const timer = clock(t);
    const path = name => page.set(new TextEncoder().encode(name + '\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        path('/var/adm/utmpx');
        const stat = () => {
            assert.equal(file(215, 4096, 4352), 0);
            return data.getBigUint64(256 + 52, true);
        };
        assert.equal(stat(), 372n);
        assert.equal(file(33, 4096, 4), 0);
        assert.equal(file(33, 4096, 2), -13);
        assert.equal(file(5, 4096, 0x102), -13);
        timer.advance(23000);
        sys.sessionStart();
        assert.equal(stat(), 744n);
        const fd = file(5, 4096, 0);
        assert.ok(fd >= 3);
        assert.equal(file(3, fd, 8192, 1), -14);
        assert.equal(file(3, fd, 5120, 80), 80);
        assert.equal(file(3, fd, 5200, 1024), 664);
        assert.equal(file(3, fd, 5120, 1), 0);
        assert.equal(file(6, fd), 0);
        assert.equal(data.getInt16(1024 + 72, true), 2);
        assert.equal(data.getInt32(1024 + 80, true), 1_800_000_000);
        const offset = 1024 + 372;
        const text = (start, len) => new TextDecoder().decode(page.slice(offset + start, offset + start + len));
        assert.equal(text(0, 5), 'root\0');
        assert.equal(text(36, 8), 'console\0');
        assert.equal(data.getInt32(offset + 68, true), Number(sys.identity(20) & 0xffffffffn));
        assert.equal(data.getInt16(offset + 72, true), 7);
        assert.equal(data.getInt32(offset + 80, true), 1_800_000_023);
        timer.advance(4000);
        assert.equal(sys.feed(1), 0);
        timer.advance(5000);
        path('/dev/console');
        stat();
        assert.equal(data.getInt32(256 + 60, true), 1_800_000_027);
    }}, timer);
});

test('getloadavg returns fixed-point kwemu activity and decays while idle', pi, async t => {
    const {vm} = guest(cpu);
    const values = new Int32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 3);
    const timer = clock(t);
    await run({vm, enter(sys) {
        assert.equal(sys.loadAverage(4096, -1), -22);
        assert.equal(sys.loadAverage(8192, 0), 0);
        assert.equal(sys.loadAverage(8192, 1), -14);
        assert.equal(sys.loadAverage(4096, 4), 3);
        assert.deepEqual([...values], [0, 0, 0]);
        timer.advance(60000);
        sys.userTime(60_000_000_000n);
        assert.equal(sys.loadAverage(4096, 1), 1);
        assert.ok(values[0] > 155 && values[0] < 165);
        assert.equal(values[1], 0);
        assert.equal(sys.loadAverage(4096, 3), 3);
        assert.ok(values[0] > values[1] && values[1] > values[2] && values[2] > 0);
        const load = (id, addr, count) => sys.processInfo(207, 5, id, addr, count);
        const expected = [...values];
        values.fill(-1);
        assert.equal(load(-3, 4096, 1), 0); // PS_MYID
        assert.deepEqual([...values], [expected[0], -1, -1]);
        assert.equal(load(-1, 4096, 4), 0); // PS_NONE, clamped to three
        assert.deepEqual([...values], expected);
        assert.equal(load(0, 4096, 0), -22);
        assert.equal(load(-1, 8192, -1), -22);
        assert.equal(load(-1, 8192, 0), 0);
        assert.equal(load(-1, 8192, 1), -14);
        timer.advance(60_000);
        assert.equal(sys.loadAverage(4096, 3), 3);
        assert.ok(values[0] > 55 && values[0] < 65);
        timer.advance(24 * 60 * 60_000);
        assert.equal(sys.loadAverage(4096, 3), 3);
        assert.deepEqual([...values], [0, 0, 0]);
    }}, timer);
});

test('PI w, uptime and who agree on the interactive console', pi, async () => {
    const lines = ['ps -ef', 'w', 'uptime', 'who', 'who -b', 'exit 0'];
    const shell = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], () => lines.shift());
    shell.mountUsr = true;
    const {result} = await run(shell);
    assert.deepEqual(result.failures, [], result.output);
    assert.equal(result.exitCode, 0, result.output);
    assert.equal(result.interpreter, '/usr/lib/amd64/ld.so.1');
    assert.match(result.output, /\/usr\/bin\/amd64\/ksh93 -i -p/);
    assert.equal(result.output.match(/1 user,\s+load average:/g)?.length, 2, result.output);
    assert.match(result.output, /^root\s+console\s+.*\sw$/m);
    assert.match(result.output, /# who\nroot\s+console\s+/);
    assert.match(result.output, /# who -b\n.*system boot/);
});

test('a noninteractive shell has boot time without a console login', pi, async () => {
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c', 'uptime']);
    shell.mountUsr = true;
    const {result} = await run(shell);
    assert.equal(result.exitCode, 0, result.output);
    assert.match(result.output, /up .*0 users,\s+load average:/);
});

test('interrupting prstat between samples resumes the same interactive shell', pi, async () => {
    const lines = ['x=41', 'prstat -Z', 'print status=$? answer=$((x+1))', 'exit 0'];
    const shell = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], () => lines.shift());
    shell.mountUsr = true;
    let samples = 0;
    shell.onPause = (ns, output) => {
        assert.match(output, /ZONEID[\s\S]+global/);
        samples++;
        shell.interrupted = true;
        return 1;
    };
    const {result} = await run(shell);
    assert.equal(samples, 1);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /status=130 answer=42/);
});

test('interactive Bash can source the root profile and return to ksh', pi, async () => {
    const lines = ['cd /root', 'bash', '. .bash_profile',
        'echo "profile=$? pager=$PAGER bash=$BASH_VERSION"', 'exit', 'echo back-in-ksh', 'exit'];
    let jumps = 0;
    const runtime = guest(cpu, (event, call, args) => {
        if (event === 256 && call === 100 && args[0] === 1) jumps++;
    }, ['/sbin/sh', '-i', '-p'], () => lines.shift() ?? null);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.ok(jumps > 0);
    assert.deepEqual(result.failures, []);
    assert.equal(result.exitCode, 0, result.output);
    assert.match(result.output, /\nprofile=0 pager=less bash=\d/);
    assert.match(result.output, /\nback-in-ksh\nsmartos# /);
});
