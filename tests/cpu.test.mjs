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
