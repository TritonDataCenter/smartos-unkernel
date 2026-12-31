import assert from 'node:assert/strict';
import {closeSync, openSync, readSync, readFileSync} from 'node:fs';
import test from 'node:test';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));

test('only Wisp workers synthesize local A records and retain stable addresses',
    {skip: !process.env.PI}, async () => {
    const image = openSync(process.env.PI, 'r');
    const read = (offset, dst) => readSync(image, dst, 0, dst.length, offset);
    const {vm} = guest(wasm('cpu'));
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    try {
        const runtime = {vm, enter(sys) {
            const sock = sys.socketCall;
            const fd = sock(230, 2, 1, 0);
            assert.ok(fd >= 3);
            page.set([2, 0, 0, 53, 127, 0, 0, 1]);
            assert.equal(sock(235, fd, 4096, 16), 0);
            function query(label, type = 1) {
                const bytes = Uint8Array.of(0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                    label.length, ...new TextEncoder().encode(label), 3, 99, 111, 109,
                    0, 0, type, 0, 1);
                page.set(bytes, 256);
                const rc = sock(240, fd, 4352, bytes.length);
                if (rc < 0) return rc;
                assert.equal(rc, bytes.length);
                const size = sock(237, fd, 4608, 512);
                assert.equal(size, bytes.length + (type === 1 ? 16 : 0));
                assert.deepEqual([...page.slice(512, 516)], [0x12, 0x34, 0x81, 0x80]);
                assert.equal(page[519], type === 1 ? 1 : 0);
                return type === 1 ? page.slice(508 + size, 512 + size).join('.') : null;
            }
            assert.equal(query('example'), -146);
            runtime.network = {};
            assert.equal(query('bad_'), -22);
            assert.equal(query('example', 28), null);
            assert.equal(query('example'), '198.18.0.1');
            assert.equal(query('another'), '198.18.0.2');
            assert.equal(query('EXAMPLE'), '198.18.0.1');
            assert.equal(sys.fileCall(6, fd), 0);
        }};
        await start(wasm('boot'), 16, read, {guest: runtime});
    } finally {
        closeSync(image);
    }
});
