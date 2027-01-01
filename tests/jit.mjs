import assert from 'node:assert/strict';
import {closeSync, openSync, readFileSync, readSync} from 'node:fs';
import test from 'node:test';
import {cpuFactory} from '../build/site/boot/jit.mjs';
import {start} from '../build/site/boot/start.mjs';
import {guest} from '../build/site/exec.mjs';

const module = name => new WebAssembly.Module(readFileSync('build/site/' + name + '.wasm'));
const create = await cpuFactory(true, module);

function loop(vm, increment) {
    const addr = Number(vm.map(4096n, 7));
    assert.ok(addr);
    // add eax, increment; jmp back
    new Uint8Array(vm.memory.buffer, addr, 5).set([0x83, 0xc0, increment, 0xeb, 0xfb]);
}

function run(vm, expected) {
    assert.equal(vm.run(400000), 0);
    assert.equal(vm.pc(), 4096n);
    assert.equal(vm.ax(), BigInt(expected));
}

for (const bits of [32, 64]) {
    test(bits + '-bit translated code survives fork and honors page changes', () => {
        const parent = create();
        loop(parent, 1);
        assert.equal(parent.start(4096n, 0n, bits), 1);
        run(parent, 200000);
        assert.ok(parent.jit.live > 0);

        const child = create();
        const src = new Uint8Array(parent.memory.buffer);
        const dst = new Uint8Array(child.memory.buffer);
        dst.set(src.subarray(0, Number(parent.unusedStart())));
        const end = Number(parent.unusedEnd());
        dst.set(src.subarray(end), end);
        child.afterFork();
        assert.equal(child.jit.live, 0);
        run(child, 400000);
        assert.ok(child.jit.live > 0);

        assert.equal(child.store(4098, 2), 0);
        run(child, 800000);
        assert.equal(child.protect32(4096, 4096, 3), 0);
        assert.equal(child.run(10), 2);
        assert.equal(child.unmap32(4096, 4096), 0);
        loop(child, 3);
        run(child, 1400000);
        run(parent, 400000);
        assert.equal(parent.jit.failed + child.jit.failed, 0);
    });
}

test('lowered JIT keeps high amd64 code and data distinct from low addresses', () => {
    const vm = create();
    assert.equal(typeof vm.__indirect_function_table.length, 'number');
    const entry = 0x100001000n;
    const code = vm.map(entry, 5);
    const data = vm.map(0x100002000n, 6);
    const low = vm.map(0x2000n, 6);
    assert.ok(code && data && low);
    // movabs $0x100002000, %rsi then loop over addl $1, (%rsi)
    const bytes = [0x48, 0xbe, 0, 0x20, 0, 0, 1, 0, 0, 0, 0x83, 0x06, 1, 0xeb, 0xfb];
    new Uint8Array(vm.memory.buffer, Number(code), bytes.length).set(bytes);
    assert.equal(vm.start(entry, 0n, 64), 1);
    assert.equal(vm.run(400001), 0);
    assert.ok(vm.jit.live > 0);
    assert.equal(vm.jit.failed, 0);
    assert.equal(vm.pc(), entry + 10n);
    const view = new DataView(vm.memory.buffer);
    assert.equal(view.getUint32(Number(data), true), 200000);
    assert.equal(view.getUint32(Number(low), true), 0);
});

test('amd64 LWPs share translated code and keep separate registers', () => {
    const vm = create();
    loop(vm, 1);
    assert.equal(vm.start(4096n, 0n, 64), 1);
    run(vm, 200000);
    assert.ok(vm.jit.live > 0);
    const regs = new BigUint64Array(vm.memory.buffer, Number(vm.lwpContext64()), 28);
    regs[14] = 29n; // RAX
    regs[17] = 4096n; // RIP
    vm.initLwp64(2);
    vm.switchLwp(1, 2);
    run(vm, 200029);
    vm.switchLwp(2, 1);
    run(vm, 400000);
});

test('missing JIT asset falls back to the native interpreter', async t => {
    const warning = t.mock.method(console, 'warn', () => {});
    const fallback = await cpuFactory(true, name => {
        if (name === 'cpu-jit32') throw Error('offline');
        return module(name);
    });
    assert.equal(warning.mock.callCount(), 1);
    const vm = fallback();
    assert.equal(vm.jit, undefined);
    loop(vm, 1);
    assert.equal(vm.start(4096n, 0n, 64), 1);
    run(vm, 200000);
});

test('compatibility worker only requests the lowered interpreter', async () => {
    const compat = await cpuFactory(false, name => {
        assert.equal(name, 'cpu');
        return module('cpu32');
    });
    const vm = compat();
    assert.equal(vm.jit, undefined);
    loop(vm, 1);
    assert.equal(vm.start(4096n, 0n, 64), 1);
    run(vm, 200000);
});

test('standalone shell runs consecutive execs with the packaged JIT', {skip: !process.env.PI}, async () => {
    const runtime = guest(create, undefined, ['/sbin/sh', '-c', '/usr/bin/uname -s; /usr/bin/uname -s']);
    runtime.mountUsr = true;
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (off, dst) => readSync(fd, dst, 0, dst.length, off);
        const {result} = await start(module('boot'), 128, read, {guest: runtime});
        assert.equal(result.exitCode, 0);
        assert.equal(result.output, 'SunOS\nSunOS\n');
    } finally {
        closeSync(fd);
    }
});

test('guest sysinfo generates and reuses a per-boot JSON cache', {skip: !process.env.PI}, async () => {
    const browser = process.env.SMARTOS_BROWSER_IMAGE === '1';
    const script = browser
        ? 'sysinfo && cat /tmp/.sysinfo.json && sysinfo && sysinfo -u && sysinfo -f'
        : 'sysinfo 2>/tmp/probes && cat /tmp/.sysinfo.json && sysinfo';
    const runtime = guest(create, undefined, ['/sbin/sh', '-c', script]);
    runtime.mountUsr = true;
    if (browser) runtime.disk = {size: 4 * 1024 ** 3};
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (off, dst) => readSync(fd, dst, 0, dst.length, off);
        const {result} = await start(module('boot'), browser ? 256 : 128, read, {guest: runtime});
        assert.equal(result.exitCode, 0, result.output);
        assert.deepEqual(result.failures, []);
        const report = result.output.slice(0, result.output.indexOf('\n}\n') + 3);
        assert.equal(result.output, report.repeat(browser ? 4 : 3));
        const info = JSON.parse(report);
        assert.equal(info.Hostname, 'unkernel');
        assert.ok(Number(info['Boot Time']) > 0);
        assert.equal(info['MiB of Memory'], browser ? '256' : '128');
        if (browser) {
            assert.equal(info['VM Capable'], false);
            assert.equal(info['Bhyve Capable'], false);
            assert.equal(info['CPU Type'], 'amd64');
            assert.deepEqual(info.Disks, {c0t0d0: {'Size in GB': 4}});
        }
        assert.equal(info['CPU Online Count'], 1);
    } finally {
        closeSync(fd);
    }
});
