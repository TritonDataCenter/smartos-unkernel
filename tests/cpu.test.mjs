import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import test from 'node:test';

const module = new WebAssembly.Module(readFileSync('build/cpu.wasm'));
const cpu = () => new WebAssembly.Instance(module).exports;

for (const [bits, opcode, event] of [
    [32, [0xcd, 0x91], 256], [64, [0x0f, 0x05], 256],
    [32, [0xcd, 0xd2], 257], [64, [0xcd, 0xd2], 257],
    [32, [0xcd, 0x80], 1], [32, [0xcd, 0x92], 8],
    [64, [0xcd, 0x91], 8],
]) {
    test(bits + '-bit ' + Buffer.from(opcode).toString('hex'), () => {
        const vm = cpu();
        const code = [0xb8, 20, 0, 0, 0, ...opcode];
        const addr = Number(vm.map(0x1000n, 5));
        assert.ok(addr);
        new Uint8Array(vm.memory.buffer, addr, code.length).set(code);
        assert.equal(vm.start(0x1000n, 0n, bits), 1);
        assert.equal(vm.run(100), event);
        assert.equal(vm.ax(), 20n);
        assert.equal(vm.pc(), event === 8 ? 0x1005n : 0x1007n);
    });
}

test('MC_INHERIT_ZERO clears child pages and forgets recycled frames', () => {
    const parent = cpu(), child = cpu();
    for (const va of [4096, 8192, 12288]) {
        assert.ok(parent.map(BigInt(va), 6));
        parent.store(va, 42);
    }
    assert.equal(parent.inheritZero(4097, 1), -22);
    assert.equal(parent.inheritZero(12288, 4097), -12);
    assert.equal(parent.inheritZero(4096, 4097), 0);
    const src = new Uint8Array(parent.memory.buffer), dst = new Uint8Array(child.memory.buffer);
    dst.set(src.subarray(0, Number(parent.unusedStart())));
    const end = Number(parent.unusedEnd());
    dst.set(src.subarray(end), end);
    child.afterFork();
    assert.equal(parent.load8(4096), 42);
    assert.equal(child.load8(4096), 0);
    assert.equal(child.load8(8192), 0);
    assert.equal(child.load8(12288), 42);
    assert.equal(child.unmap32(4096, 1), 0);
    assert.ok(child.map(4096n, 6));
    child.store(4096, 73);
    child.store(8192, 1);
    child.afterFork();
    assert.equal(child.load8(4096), 73);
    assert.equal(child.load8(8192), 0);
});

test('reject bad mappings and enforce execute permission', () => {
    const vm = cpu();
    for (const va of [0n, 1n, 1n << 48n])
        assert.equal(vm.map(va, 5), 0n);
    assert.ok(vm.map(4096n, 6));
    assert.equal(vm.map(4096n, 5), 0n);
    assert.equal(vm.start(4096n, 0n, 64), 1);
    assert.equal(vm.run(10), 2);
    assert.equal(vm.fault(), 4096n);
});

test('i386 GS accesses the thread descriptor and exposes the illumos selector', () => {
    const vm = cpu();
    const code = Number(vm.map(0x1000n, 5));
    new Uint8Array(vm.memory.buffer, code, 8).set([0x65, 0xa1, 0, 0, 0, 0, 0xcd, 0x91]);
    vm.map(0x2000n, 6);
    vm.store(0x2120, 42);
    assert.equal(vm.start(0x1000n, 0x2ff0n, 32), 1);
    assert.equal(vm.private32(2, 0x2120), -48);
    assert.equal(vm.private32(1, 0x2120), 0x1c3);
    assert.equal(vm.run(100), 256);
    assert.equal(vm.reg32(0), 0x1c3);
    assert.equal(vm.reg32(11), 42);
    assert.equal(vm.reg32(14), 0x1008);
    assert.equal(vm.reg32(17), 0x2ff0);
});

test('munmap flushes cached code and recycles clean frames across holes', () => {
    const vm = cpu();
    const code = vm.map(4096n, 5);
    new Uint8Array(vm.memory.buffer, Number(code), 4).set([0xcd, 0x91, 0xcd, 0x91]);
    vm.map(12288n, 6);
    vm.map(16384n, 6);
    vm.store(16384, 23);
    assert.equal(vm.start(4096n, 0n, 32), 1);
    assert.equal(vm.run(10), 256);
    for (const [addr, len] of [[4097, 1], [4096, 0], [0xfffff000, 4097]])
        assert.equal(vm.unmap32(addr, len), -22);
    assert.equal(vm.load8(4096), 0xcd);
    assert.equal(vm.unmap32(4096, 8193), 0);
    assert.equal(vm.unmap32(4096, 1), 0);
    assert.equal(vm.load8(12288), -1);
    assert.equal(vm.load8(16384), 23);
    assert.equal(vm.run(10), 2);
    const high = vm.unusedStart();
    assert.ok(vm.map(8192n, 6));
    assert.equal(vm.map(4096n, 6), code);
    assert.equal(vm.unusedStart(), high);
    assert.equal(vm.load8(4098), 0);
    assert.equal(vm.load8(8192), 0);
});

test('mprotect checks every page before changing write access', () => {
    const vm = cpu();
    vm.map(4096n, 5);
    assert.equal(vm.store(4096, 1), -1);
    assert.equal(vm.protect32(4096, 4097, 7), -12);
    assert.equal(vm.store(4096, 1), -1);
    assert.equal(vm.protect32(4096, 4096, 7), 0);
    assert.equal(vm.store(4096, 1), 0);
    assert.equal(vm.protect32(4096, 4096, 5), 0);
    assert.equal(vm.store(4096, 1), -1);
});

test('user copies obey page permissions and handle overlapping ranges', () => {
    const vm = cpu();
    vm.map(4096n, 6);
    vm.map(8192n, 6);
    vm.map(12288n, 4);
    for (let i = 0; i < 8; i++) vm.store(8188 + i, i + 1);
    assert.equal(vm.uucopy(8188, 8190, 8), 0);
    for (let i = 0; i < 8; i++) assert.equal(vm.load8(8190 + i), i + 1);
    assert.equal(vm.uucopy(8190, 12288, 2), -14);
    assert.equal(vm.uucopy(4095, 4096, 1), -14);
    assert.equal(vm.uucopy(0xffffffff, 4096, 2), -14);
    assert.equal(vm.uucopy(0, 0, 0), 0);
});

test('LWP register sets have independent stacks and TLS on shared pages', () => {
    const vm = cpu();
    const addr = Number(vm.map(4096n, 5));
    new Uint8Array(vm.memory.buffer, addr, 8).set([0x65, 0xa1, 0, 0, 0, 0, 0xcd, 0x91]);
    vm.map(8192n, 6);
    vm.store(8192, 17);
    vm.store(8196, 31);
    vm.start(4096n, 10000n, 32);
    vm.private32(1, 8192);
    vm.initLwp(2, 8196, 4096, 11000);
    vm.switchLwp(1, 2);
    assert.equal(vm.reg32(17), 11000);
    assert.equal(vm.run(10), 256);
    assert.equal(vm.ax(), 31n);
    vm.switchLwp(2, 1);
    assert.equal(vm.reg32(17), 10000);
    assert.equal(vm.run(10), 256);
    assert.equal(vm.ax(), 17n);
});

test('amd64 worker starts with native argument, stack and independent FS base', () => {
    const vm = cpu();
    const code = Number(vm.map(4096n, 5));
    // mov %fs:0, %rax then syscall
    new Uint8Array(vm.memory.buffer, code, 11).set([0x64, 0x48, 0x8b, 4, 0x25, 0, 0, 0, 0, 15, 5]);
    vm.map(8192n, 6);
    vm.store(8192, 17);
    vm.store(8200, 31);
    vm.start(4096n, 10000n, 64);
    vm.private64(0, 8192n);
    const regs = new BigUint64Array(vm.memory.buffer, Number(vm.lwpContext64()), 28);
    regs[8] = 0x123456789n;
    regs[17] = 4096n;
    regs[20] = 11000n;
    regs[26] = 8200n;
    vm.initLwp64(2);
    vm.switchLwp(1, 2);
    assert.equal(vm.arg64(0), 0x123456789n);
    assert.equal(vm.reg32(17), 11000);
    assert.equal(vm.run(10), 256);
    assert.equal(vm.ax(), 31n);
    vm.switchLwp(2, 1);
    assert.equal(vm.reg32(17), 10000);
    assert.equal(vm.run(10), 256);
    assert.equal(vm.ax(), 17n);
});

test('fresh x87 stack accepts the first integer conversion', () => {
    const vm = cpu();
    const addr = Number(vm.map(4096n, 5));
    const data = new DataView(vm.memory.buffer, Number(vm.map(8192n, 6)), 4096);
    data.setInt32(0, 3, true);
    new Uint8Array(vm.memory.buffer, addr, 14).set([
        0xdb, 0x05, 0, 0x20, 0, 0, // fildl 0x2000
        0xdd, 0x1d, 8, 0x20, 0, 0, // fstpl 0x2008
        0xcd, 0x91
    ]);
    vm.start(4096n, 10000n, 32);
    assert.equal(vm.run(10), 256);
    assert.equal(data.getFloat64(8, true), 3);
});

test('the fork copy skips only frames the allocator has never touched', () => {
    const vm = cpu();
    const first = vm.unusedStart(), end = vm.unusedEnd();
    assert.ok(end - first >= 256n * 1024n * 1024n);
    assert.ok(end <= BigInt(vm.memory.buffer.byteLength));
    const pointer = vm.map(4096n, 6);
    assert.ok(pointer >= first);
    assert.equal(pointer + 4096n, vm.unusedStart());
    assert.equal(vm.unusedEnd(), end);
    vm.store(4096, 42);
    assert.equal(vm.load8(4096), 42);
});

test('amd64 signal entry and return preserve full-width registers and TLS', () => {
    const vm = cpu();
    assert.equal(vm.start(4096n, 12272n, 64), 1);
    vm.private64(0, 8192n);
    const frame = new BigUint64Array(vm.memory.buffer, Number(vm.lwpContext64()), 28);
    vm.capture64();
    assert.equal(frame[17], 4096n);
    assert.equal(frame[20], 12272n);
    assert.equal(frame[26], 8192n);
    const initial = frame.slice();
    initial[8] = 0x123456789abcdef0n;
    frame[17] = 5000n;
    frame[20] = 11192n;
    frame[8] = 16n;
    frame[26] = 8448n;
    vm.signal64(1);
    assert.equal(vm.pc(), 5000n);
    assert.equal(vm.arg64(0), 16n);
    frame.set(initial);
    vm.signal64(0);
    vm.capture64();
    assert.equal(vm.pc(), 4096n);
    assert.equal(vm.arg64(0), 0x123456789abcdef0n);
    assert.equal(frame[20], 12272n);
    assert.equal(frame[26], 8192n);
});
