import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readFileSync, readSync} from 'node:fs';
import {guest} from '../exec.mjs';
import {start} from '../boot/start.mjs';

test('lofi keeps hot segments while streaming through /usr', {skip: !process.env.PI}, async () => {
    const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
    const {vm} = guest(wasm('cpu'));
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    page.set(new TextEncoder().encode('/devices/pseudo/lofi@1:disk\0'));
    let reads = 0;
    const image = openSync(process.env.PI, 'r');
    function read(offset, dst) {
        reads++;
        return readSync(image, dst, 0, dst.length, offset);
    }

    function enter(sys) {
        assert.equal(sys.shellUsr(), 0);
        const fd = sys.fileCall(5, 4096, 0);
        assert.ok(fd >= 0);
        function segment(index) {
            const offset = index * 128 * 1024 + 8192;
            assert.equal(sys.seek(fd, BigInt(offset), 0), offset);
            assert.equal(sys.fileCall(3, fd, 4352, 2048), 2048);
            return page.slice(256, 256 + 2048);
        }

        const superblock = segment(0);
        assert.equal(new DataView(superblock.buffer).getUint32(1372, true), 0x11954);
        const cold = segment(1);
        for (let i = 2; i <= 32; i++) {
            segment(i);
            const before = reads;
            assert.deepEqual(segment(0), superblock);
            assert.equal(reads, before, 'hot superblock was reloaded');
        }
        const before = reads;
        assert.deepEqual(segment(1), cold);
        assert.ok(reads > before, 'cold segment should have been evicted');
        assert.equal(sys.fileCall(6, fd), 0);
    }

    try {
        await start(wasm('boot'), 16, read, {guest: {vm, enter}});
    } finally {
        closeSync(image);
    }
});
