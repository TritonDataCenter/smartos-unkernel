import test from 'node:test';
import assert from 'node:assert/strict';
import {openSync, readSync, closeSync, readFileSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';
import {blockIO} from '../boot/block.mjs';

test('a disk write waits for flush and reports quota and I/O failures', async () => {
    const memory = new WebAssembly.Memory({initial:1});
    new Uint8Array(memory.buffer)[0] = 42;
    const seen = [];
    const disk = {
        size: 512,
        async write(off, [data]) {
            memory.grow(1);
            seen.push([off, data[0]]);
        },
        async flush() { seen.push('flush'); }
    };
    const write = off => blockIO(disk, memory, 1, off, 0, 1);
    assert.equal(await write(512n), -22);
    assert.equal(await write(-1n), -22);
    assert.equal(await write(511n), 0);
    assert.deepEqual(seen, [[511, 42], 'flush']);
    disk.flush = async () => { throw new Error('failed flush'); };
    assert.equal(await write(0n), -5);
    disk.write = async () => { throw new DOMException('full', 'QuotaExceededError'); };
    assert.equal(await write(0n), -28);
});

for (const suffix of ['', '32']) {
    test('whole-disk offsets, media ioctls and descriptor modes (wasm' + (suffix || '64') + ')',
        {skip: !process.env.PI}, async () => {
        const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + suffix + '.wasm'));
        const runtime = guest(wasm('cpu'));
        const {vm} = runtime;
        const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
        const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
        const operations = [];
        runtime.disk = {
            size: 2 ** 32,
            async write(off, [src]) { operations.push([off, ...src]); },
            async read(off, [dst]) { operations.push(off); dst.fill(17); },
            async flush() { operations.push('flush'); }
        };
        runtime.enter = async (sys, files, events, promising) => {
            assert.equal(typeof sys.asyncify_get_state === 'function', suffix === '32',
                'only the Wasm32 disk test should use the Asyncify build');
            const call = promising(sys.fileCall);
            bytes.set(new TextEncoder().encode('/dev/dsk/c0t0d0\0'));
            const fd = sys.fileCall(225, 4096, 2, 0);
            assert.equal(sys.diskFd(fd), 1);
            assert.equal(await call(54, fd, 0x430, 4352), 0);
            assert.equal(view.getUint32(260, true), 512);
            assert.equal(view.getBigUint64(264, true), 8388608n);
            assert.equal(view.getUint32(272, true), 4096);
            assert.equal(await call(54, fd, 0x42a, 8191), -14);
            assert.equal(await call(54, fd, 0x422, 0), 0);
            assert.equal(sys.seek(fd, 0n, 2), -79);
            assert.equal(sys.seek64(fd, -1n, 2), 4294967295n);
            bytes[512] = 99;
            assert.equal(await call(4, fd, 4608, 2), -28);
            assert.equal(await call(4, fd, 4608, 1), 1);
            assert.equal(await call(3, fd, 4608, 1), 0);
            assert.equal(await call(222, fd, 4608, 1, 0xf0000000, 0), 1);
            assert.equal(bytes[512], 17);
            assert.equal(await call(223, fd, 4608, 1, 0, 1), -28);
            assert.equal(await call(223, fd, 4608, 1, 10, 0), 1);
            assert.equal(sys.seek64(fd, 0n, 1), 4294967296n);
            assert.equal(await call(58, fd, 2), 0);
            assert.equal(await call(4, sys.fileCall(225, 4096, 0), 4608, 1), -9);
            assert.equal(await call(3, sys.fileCall(225, 4096, 1), 4608, 1), -9);
            assert.deepEqual(operations,
                ['flush', [4294967295, 99], 'flush', 0xf0000000, [10, 17], 'flush', 'flush']);
        };
        const fd = openSync(process.env.PI, 'r');
        try {
            await start(wasm('boot'), 16, (off, dst) => readSync(fd, dst, 0, dst.length, off),
                {guest:runtime});
        } finally {
            closeSync(fd);
        }
    });
}
