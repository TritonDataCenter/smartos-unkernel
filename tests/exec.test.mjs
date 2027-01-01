import {openAsBlob, readFileSync} from 'node:fs';
import test from 'node:test';
import assert from 'node:assert/strict';
import {openArchive} from '../archive.mjs';
import {commitAnonymous, readVector, TOP, STACK, PAGE} from '../image.mjs';
import {amd64Args} from '../process.mjs';
import {spawnArgs} from '../spawn.mjs';
import {load, probe, describe, executionProgress, transferPulse} from '../exec.mjs';

test('only new image data extends execution and each command stays bounded', () => {
    const mib = 1024 * 1024;
    const guest = {receiveBytes: 8 * mib, networkBytes: 128 * mib};
    let staged = 128 * mib;
    const sys = {stageBytes: () => staged};
    const extend = executionProgress(guest, sys);
    assert.equal(extend(), false);
    staged += 64 * mib - 1;
    guest.networkBytes += 64 * mib - 1;
    assert.equal(extend(), false);
    staged++;
    assert.equal(extend(), true);
    assert.equal(extend(), false);
    for (let i = 0; i < 3; i++) {
        guest.networkBytes += 64 * mib;
        assert.equal(extend(), true);
    }
    guest.networkBytes += 64 * mib;
    assert.equal(extend(), false);
    for (let i = 4; i < 128; i++) {
        guest.receiveBytes += 4 * mib;
        assert.equal(extend(), true);
    }
    guest.receiveBytes += 4 * mib;
    assert.equal(extend(), false);
    const next = executionProgress(guest, sys);
    assert.equal(next(), false);
    guest.receiveBytes += 4 * mib;
    assert.equal(next(), true);
    assert.equal(executionProgress()(), false);
});

test('V8 commits only aligned anonymous ranges within a PROT_NONE reservation', () => {
    const vm = new WebAssembly.Instance(new WebAssembly.Module(readFileSync('build/cpu.wasm'))).exports;
    const maps = [{base:4096, length:8192, prot:0}, {base:12288, length:4096, prot:3}];
    const commit = (base, len, prot, flags = 0x112) =>
        commitAnonymous(vm, maps, [base, len, prot, flags, 0xffffffff, 0]);
    assert.equal(commit(4097, 1, 7), -22);
    assert.equal(commit(4096, 1, 7, 0x12), -22);
    assert.equal(commit(12288, 1, 7), -12);
    assert.equal(commit(8192, 4097, 7), -12);
    assert.equal(commit(8192, 4096, 7), 8192);
    assert.equal(vm.store(8192, 42), 0);
    assert.equal(commit(8192, 4096, 1), 8192);
    assert.equal(vm.load8(8192), 0);
    assert.equal(vm.store(8192, 42), -1);
    assert.equal(commit(8192, 4096, 0), 8192);
    assert.equal(vm.load8(8192), -1);
});

test('stack guard replacement is limited to the bottom page and PROT_NONE is reversible', () => {
    const vm = new WebAssembly.Instance(new WebAssembly.Module(readFileSync('build/cpu.wasm'))).exports;
    const base = TOP - STACK;
    const replace = (addr, len) => commitAnonymous(vm, [], [addr, len, 3, 0x112, 0xffffffff, 0]);
    assert.ok(vm.map(BigInt(base), 6));
    assert.equal(vm.store(base, 1), 0);
    assert.equal(replace(base, PAGE * 2), -12);
    assert.equal(replace(base + PAGE, PAGE), -12);
    assert.equal(replace(base, PAGE), base);
    assert.equal(vm.load8(base), 0);
    assert.equal(vm.store(base, 42), 0);
    assert.equal(vm.protect32(base, PAGE, 0), 0);
    assert.equal(vm.load8(base), -1);
    assert.equal(vm.store(base, 0), -1);
    assert.equal(vm.protect32(base, PAGE, 3), 0);
    assert.equal(vm.load8(base), 42);
    assert.equal(vm.protect32(base, PAGE, 0), 0);
    assert.equal(vm.unmap32(base, PAGE), 0);
    assert.equal(vm.resident(base, PAGE), 0);
});

test('reject truncated archives and wrong filesystem', async () => {
    await assert.rejects(openArchive(new Blob()), /outside boot archive/);
    await assert.rejects(openArchive(new Blob([new Uint8Array(10240)])), /UFS1/);
});

test('UFS probe crosses indirect tables and preserves sparse holes', async () => {
    const block = 4096, fanout = block / 4;
    const first = (12 + fanout) * block;
    const second = first + block * fanout;
    const bytes = new Uint8Array(second + block);
    const view = new DataView(bytes.buffer);
    const word = (offset, value) => view.setUint32(offset, value, true);
    const sb = 8192;
    word(sb + 1372, 0x11954);
    for (const [field, value] of [[4, 3], [12, block], [13, block], [46, 16], [47, 4096]])
        word(sb + field * 4, value);
    const root = 3 * block + 2 * 128, file = root + 128;
    view.setUint16(root, 0x4000, true);
    word(root + 8, 12);
    word(root + 40, 4);
    word(4 * block, 3);
    view.setUint16(4 * block + 4, 12, true);
    view.setUint16(4 * block + 6, 1, true);
    bytes[4 * block + 8] = 120; // x
    view.setUint16(file, 0x8000, true);
    word(file + 8, second + 1);
    word(file + 40 + 13 * 4, 5);
    word(5 * block, 6);
    word(5 * block + 4, 7);
    word(6 * block, 8);
    word(7 * block, 9);
    bytes[8 * block] = 42;
    bytes[9 * block] = 43;
    const read = await openArchive(new Blob([bytes]));
    const data = await read('/x');
    assert.equal(data.length, second + 1);
    assert.equal(data[first - 1], 0);
    assert.equal(data[first], 42);
    assert.equal(data[second - 1], 0);
    assert.equal(data[second], 43);
    word(file + 8, bytes.length + 1);
    const invalid = await openArchive(new Blob([bytes]));
    await assert.rejects(invalid('/x'), /too large/);
});

test('reject foreign ELF before mapping', () => {
    const elf = new Uint8Array(52);
    elf.set([127, 69, 76, 70, 2, 1]);
    assert.throws(() => load(null, elf, 0), /x86 ELF/);
});

test('amd64 read rejects high buffer pointers and sizes while ignoring unused registers', () => {
    const regs = [0n, 4096n, 16n, -1n, -1n, -1n];
    const vm = {ax: () => 3n, arg64: i => regs[i]};
    assert.deepEqual(amd64Args(vm).slice(0, 3), [0, 4096, 16]);
    regs[1] += 1n << 32n;
    assert.equal(amd64Args(vm), undefined);
    regs[1] = 4096n;
    regs[2] = -1n;
    assert.equal(amd64Args(vm), undefined);
});

test('amd64 pset checks output pointers and permits signed set IDs and counts', () => {
    const regs = [5n, -3n, 4096n, -1n, -1n, -1n];
    const vm = {ax: () => 207n, arg64: i => regs[i]};
    assert.deepEqual(amd64Args(vm).slice(0, 4), [5, 0xfffffffd, 4096, 0xffffffff]);
    regs[2] += 1n << 32n;
    assert.equal(amd64Args(vm), undefined);
    regs.splice(0, 5, 3n, -1n, 0n, 4096n, 1n << 32n);
    assert.equal(amd64Args(vm), undefined);
    regs.splice(0, 3, 6n, 0n, 1n << 32n);
    assert.equal(amd64Args(vm), undefined);
});

test('amd64 door arguments check only fields used by the subcode', () => {
    const regs = [3n, 4096n, -1n, -1n, -1n, 3n];
    const vm = {ax: () => 201n, arg64: i => regs[i]};
    assert.deepEqual(amd64Args(vm).slice(0, 2), [3, 4096]);
    regs[1] += 1n << 32n;
    assert.equal(amd64Args(vm), undefined);
    regs.splice(0, 6, 0n, 0n, 0n, 65536n, 4096n, 10n);
    assert.equal(amd64Args(vm)[3], 65536);
    regs[3] += 1n << 32n;
    assert.equal(amd64Args(vm), undefined);
});

test('amd64 faccessat validates the pathname but accepts sign-extended descriptors', () => {
    const regs = [-1n, 4096n, 1n, 4n, -1n, -1n];
    const vm = {ax: () => 45n, arg64: i => regs[i]};
    assert.equal(amd64Args(vm)[0], 0xffffffff);
    regs[1] += 1n << 32n;
    assert.equal(amd64Args(vm), undefined);
});

test('amd64 argv pointers are eight bytes and cannot alias low guest pages', () => {
    const bytes = new Uint8Array(64);
    const vm = {load8: i => bytes[i] ?? -1};
    bytes.set([40, 0, 0, 0, 0, 0, 0, 0, 42], 8);
    bytes.set([97, 0, 98, 0], 40);
    assert.deepEqual(readVector(vm, 8, true), ['a', 'b']);
    assert.deepEqual(readVector(vm, 8), ['a']);
    bytes[12] = 1;
    assert.equal(readVector(vm, 8, true), undefined);
    assert.equal(readVector(vm, 60, true), undefined);
});

test('PI linker returns from realtime and reaches systeminfo', {skip: !process.env.PI}, async () => {
    const wasm = new WebAssembly.Module(readFileSync('build/cpu.wasm'));
    const result = await probe(wasm, await openAsBlob(process.env.PI));
    assert.equal(result.clocks, 1);
    assert.equal(result.event, 256);
    assert.equal(result.eax, 139);
    assert.ok(result.instructions > 0);
    assert.match(describe(result), /systeminfo/);
});

test('native spawn decodes redirected streams and SIGPIPE reset before fork', () => {
    const memory = new Uint8Array(512);
    const vm = {load8: addr => memory[addr] ?? -1};
    const words = new Uint32Array(memory.buffer, 4);
    words.set([209, 161, 0, 64, 64, 3, 148, 12, 160, 1, 0, 0]);
    words[12] = 4;
    words[16] = 0x1000;
    for (let i = 0; i < 3; i++)
        words.set([28, 2, 0, 0, 0, 3 + i * 2, i], 28 + 7 * i);
    memory.set(new TextEncoder().encode('/usr/bin/sh\0\0'), 4 + 196);
    words.set([28, 4, 0, 1, 4, 0], 63);
    memory.set(new TextEncoder().encode('zfs\0'), 280);
    const decode = () => spawnArgs(vm, [0, 4, 209, 256, 28]);
    assert.deepEqual(decode(), {argv: ['zfs'], environment: [], resetPipe: true,
        dup: [[3, 0], [5, 1], [7, 2]]});
    words[34] = 3;
    assert.equal(decode(), -48);
    words[34] = 0;
    words[29] = 1;
    assert.equal(decode(), -48);
    words[29] = 2;
    words[16] = 0x1001;
    assert.equal(decode(), -48);
    words[16] = 0x1000;
    words[4] = 0xffffffff;
    assert.equal(decode(), -22);
});

test('spawn checks vector boundaries, string counts and unsupported actions', () => {
    const memory = new Uint8Array(256);
    const vm = {load8: addr => memory[addr] ?? -1};
    const words = new Uint32Array(memory.buffer);
    words.set([112, 64, 0, 64], 1);
    words.set([32, 8, 0, 2, 4, 1], 32);
    memory.set(new TextEncoder().encode('a\0b\0C=d\0'), 152);
    const decode = (ptr = 128, size = 32) => spawnArgs(vm, [0, 4, 112, ptr, size]);
    assert.deepEqual(decode(), {argv: ['a', 'b'], environment: ['C=d']});
    assert.equal(decode(240), -14);
    assert.equal(decode(128, 23), -22);
    assert.equal(decode(128, 0xffffffff), -7);
    words[5] = 1;
    assert.equal(decode(), -48);
    words[5] = 0;
    words[35] = 3;
    assert.equal(decode(), -22);
    words[35] = 2;
    words[36] = 9;
    assert.equal(decode(), -22);
    words[36] = 4;
    memory[159] = 65;
    assert.equal(decode(), -22);
});

test('the desktop watchdog only extends for fresh transfer progress', () => {
    const mib = 1024 * 1024;
    const runtime = {networkBytes: 237 * mib};
    let staged = 0;
    const sys = {stageBytes: () => staged};
    const pulse = transferPulse(runtime, sys);
    assert.equal(pulse(), false);
    runtime.networkBytes += 4 * mib - 1;
    assert.equal(pulse(), false);
    runtime.networkBytes++;
    assert.equal(pulse(), true);
    assert.equal(pulse(), false);
    staged += 4 * mib;
    assert.equal(pulse(), true);
    runtime.receiveBytes = 8 * mib;
    assert.equal(pulse(), true);
    assert.equal(transferPulse(runtime, sys)(), false);
});
