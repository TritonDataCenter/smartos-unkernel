import {openAsBlob, readFileSync} from 'node:fs';
import test from 'node:test';
import assert from 'node:assert/strict';
import {probe} from '../exec.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const cpu = wasm('cpu'), kernel = wasm('kernel');

test('illumos platform queries respect count, errno and page permissions', () => {
    const vm = new WebAssembly.Instance(cpu).exports;
    const {query} = new WebAssembly.Instance(kernel, {user: {store: vm.store}}).exports;
    const addr = Number(vm.map(4096n, 6));
    const buf = new Uint8Array(vm.memory.buffer, addr, 4096);
    vm.map(8192n, 5);
    assert.equal(query(5, 4096, 6), 6);
    assert.equal(Buffer.from(buf.subarray(0, 6)).toString(), 'i86pc\0');
    assert.equal(query(513, 4096, 3), 6);
    assert.equal(buf[2], 0);
    assert.equal(buf[3], 112);
    assert.equal(query(5, 0, 0), 6);
    assert.equal(query(5, 0, -1), -22);
    assert.equal(query(5, 8192, 10), -14);
    assert.equal(query(5, 8190, 10), -14);
    assert.equal(query(5, 0, 1), -14);
    assert.equal(query(258, 4096, 5), -22);
    for (const cmd of [516, 519]) {
        assert.equal(query(cmd, 4096, 5), 5);
        assert.equal(Buffer.from(buf.subarray(0, 5)).toString(), 'i386\0');
    }
    for (const [cmd, value] of [[1,'SunOS'], [2,'unkernel'], [3,'5.11'], [4,'wasm64'],
        [8,'unkernel'], [514,'i386'], [518,'wasm64'], [520,'64']]) {
        assert.equal(query(cmd, 4096, 40), value.length + 1);
        assert.equal(Buffer.from(buf.subarray(0, value.length + 1)).toString(), value + '\0');
    }
    assert.equal(query(517, 4096, 5), -22);
});

test('PI executes through SI_MACHINE and three maps to resolvepath', {skip: !process.env.PI}, async () => {
    const result = await probe(cpu, await openAsBlob(process.env.PI), kernel);
    assert.deepEqual(result.queries, [{cmd: 5, result: 6}]);
    assert.equal(result.event, 256);
    assert.equal(result.eax, 209);
    assert.deepEqual(result.mappings.map(m => m.length), [32, 4096, 4096]);
    assert.equal(result.path, "/lib/ld.so.1");
});

test('vmem initialization, page rounding, exhaustion and reuse', () => {
    const vm = new WebAssembly.Instance(cpu).exports;
    const sys = new WebAssembly.Instance(kernel, {user: {store: vm.store}}).exports;
    const alloc = len => sys.reserve(0, len, 3, 0x102, -1, 0);
    assert.equal(sys.initArenas(), 1);
    assert.equal(sys.initArenas(), 0);
    assert.equal(alloc(0), -22);
    assert.equal(sys.reserve(0, 32, 7, 0x112, -1, 0), -22);
    const a = alloc(32), b = alloc(4096);
    assert.equal(a, 0x40000000);
    assert.equal(b, a + 4096);
    const rest = 4 * 1024 * 1024 - 8192;
    const tail = alloc(rest);
    assert.equal(tail, b + 4096);
    assert.equal(alloc(1), -12);
    sys.release(a, 32);
    assert.equal(alloc(4096), a);
    sys.release(a, 4096);
    sys.release(tail, rest);
    sys.release(b, 4096);
    assert.equal(alloc(rest + 8192), a);
});

test('resident check covers each page, wrap and missing pages', () => {
    const vm = new WebAssembly.Instance(cpu).exports;
    vm.map(4096n, 6);
    assert.equal(vm.resident(4096, 4096), 1);
    assert.equal(vm.resident(4096, 4097), 0);
    assert.equal(vm.resident(4097, 1), 0);
    assert.equal(vm.resident(0xfffff000, 8192), 0);
    vm.map(8192n, 6);
    assert.equal(vm.resident(4096, 4097), 1);
});

test('MAP_ALIGN selects an aligned anonymous range and rejects invalid sizes', () => {
    const vm = new WebAssembly.Instance(cpu).exports;
    const sys = new WebAssembly.Instance(kernel, {user: {store: vm.store}}).exports;
    const alloc = align => sys.reserve(align, 4096, 7, 0x80000302, -1, 0);
    assert.equal(sys.initArenas(), 1);
    assert.equal(alloc(0), 0x40000000);
    assert.equal(alloc(1024), -22);
    assert.equal(alloc(12288), -22);
    assert.equal(alloc(65536), 0x40010000);
});
