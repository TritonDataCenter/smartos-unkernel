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
});

test('PI executes through SI_MACHINE to mmap', {skip: !process.env.PI}, async () => {
    const result = await probe(cpu, await openAsBlob(process.env.PI), kernel);
    assert.deepEqual(result.queries, [{cmd: 5, result: 6}]);
    assert.equal(result.event, 256);
    assert.equal(result.eax, 115);
});
