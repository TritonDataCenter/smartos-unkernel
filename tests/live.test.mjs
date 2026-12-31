import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readSync, readFileSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const boot = wasm('boot'), cpu = wasm('cpu');
const pi = {skip: !process.env.PI};

async function run(runtime) {
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
        return await start(boot, 16, read, {guest: runtime});
    } finally {
        closeSync(fd);
    }
}

test('linker resolves both loaded objects during the kernel worker lifetime', pi, async () => {
    const {result, events} = await run(guest(cpu));
    assert.deepEqual(result.paths.slice(0, 2), [
        {path: '/lib/ld.so.1', result: 12}, {path: '/sbin/init', result: 10}
    ]);
    assert.ok(result.instructions > 12954);
    assert.deepEqual(events.at(-1), [9, 6, 0]);
});

test('resolvepath uses UFS inodes, follows links and respects guest buffers', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        function resolve(path, size = 1024) {
            page.fill(0);
            page.set(new TextEncoder().encode(path));
            page.fill(255, 2048);
            const n = sys.resolve(4096, 6144, size);
            if (n < 0) return n;
            assert.equal(page[2048 + n], 255);
            return new TextDecoder().decode(page.subarray(2048, 2048 + n));
        }
        assert.equal(resolve('///lib/./../sbin/init'), '/sbin/init');
        assert.equal(resolve('/sbin/sh'), '/usr/bin/i86/ksh93');
        assert.equal(resolve('/bin/ls'), '/usr/bin/ls');
        assert.equal(resolve('/missing'), -2);
        assert.equal(resolve('/lib/ld.so.1/'), -20);
        assert.equal(resolve('/sbin/init', 3), '/sb');
        assert.equal(sys.resolve(4096, 8192, 10), -14);
        assert.equal(sys.resolve(8192, 6144, 10), -14);
        assert.equal(sys.resolve(8192, 8192, 0), 0);
        assert.equal(resolve('/' + 'a'.repeat(1023)), -78);
    }});
});
