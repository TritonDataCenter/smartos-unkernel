import test from 'node:test';
import assert from 'node:assert/strict';
import {openSync, closeSync, readSync, readFileSync} from 'node:fs';
import {guest} from '../exec.mjs';
import {start} from '../boot/start.mjs';
import {processCall} from '../process.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const pi = {skip: !process.env.PI};
const cv = 5120, mutex = 5184, timeout = 5248;

async function run(check) {
    const {vm} = guest(wasm('cpu'));
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    const fd = openSync(process.env.PI, 'r');
    let ms = 0;
    try {
        const clock = {now: () => ms, idle: async ns => { ms += Number(ns) / 1e6; }};
        await start(wasm('boot'), 16, (off, dst) => readSync(fd, dst, 0, dst.length, off),
            {clock, guest: {vm, enter(sys) {
                assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
                data.setUint32(36, 56 * 8 + 3, true);
                check(sys, bytes, data, vm, () => { ms += 100; });
            }}});
    } finally {
        closeSync(fd);
    }
}

test('private conditions release the mutex and signal or broadcast only matching waiters', pi, async () => {
    await run((sys, bytes) => {
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        assert.equal(sys.createLwp(4096, 0, 0), 3);
        for (const id of [2, 3]) {
            assert.equal(sys.lwpMutex(mutex, id - 1, 0), 0);
            assert.equal(sys.condWait(cv, mutex, 0), id);
            assert.equal(bytes[mutex - 4096 + 15], 0);
            assert.equal(bytes[cv - 4096 + 3], 1);
        }
        assert.equal(sys.broadcast(cv + 32), 0);
        assert.equal(sys.switchLwp(0), 0);
        assert.equal(sys.broadcast(cv, 1), 0);
        assert.equal(bytes[cv - 4096 + 3], 1);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.switchLwp(0), 3);
        assert.equal(sys.broadcast(cv), 0);
        assert.equal(bytes[cv - 4096 + 3], 0);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.switchLwp(0), 2);
    });
});

test('mutex wakeup transfers ownership and timed condition expiry reports ETIME', pi, async () => {
    await run((sys, bytes, data, vm, advance) => {
        const off = mutex - 4096;
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        assert.equal(sys.lwpMutex(mutex, 42, 0), 0);
        assert.equal(sys.switchLwp(0), 2);
        assert.equal(sys.lwpMutex(mutex, 77, 0), 1);
        assert.equal(bytes[off + 14], 1);
        data.setUint32(off + 12, 0, true); // libc clears the lock before wakeup
        assert.equal(sys.lwpMutex(mutex, 0, 1), 0);
        assert.equal(bytes[off + 14], 0);
        assert.equal(bytes[off + 15], 1);
        assert.equal(data.getBigUint64(off + 16, true), 77n);
        assert.equal(sys.switchLwp(0), 2);
        data.setUint32(timeout - 4096 + 4, 50000000, true);
        assert.equal(sys.condWait(cv, mutex, timeout), 1);
        assert.equal(sys.switchLwp(0), 0);
        advance();
        assert.equal(sys.switchLwp(0), 2);
        assert.equal(sys.parkError(), -62);
        assert.equal(sys.parkError(), 0);
    });
});

test('invalid and unsupported waits preserve the lock and schedctl stays outside the anonymous arena', pi, async () => {
    await run((sys, bytes, data, vm) => {
        assert.equal(sys.lwpMutex(mutex, 42, 0), 0);
        assert.equal(sys.condWait(cv, mutex, 0), -45);
        assert.equal(sys.condWait(cv, 8192, 0), -14);
        assert.equal(sys.condWait(8192, mutex, 0), -14);
        assert.equal(sys.condWait(cv, mutex, 8192), -14);
        bytes[cv - 4096 + 4] = 1;
        assert.equal(sys.condWait(cv, mutex, 0), -48);
        assert.equal(bytes[mutex - 4096 + 15], 1);
        assert.equal(bytes[cv - 4096 + 3], 0);
        assert.equal(data.getBigUint64(mutex - 4096 + 16, true), 42n);
        let result;
        const probe = {...vm, ax: () => 206n, result64: value => { result = value; }};
        assert.ok(processCall(probe, sys, []));
        assert.equal(result, 0xc0000000n);
        assert.equal(vm.resident(0x50000000, 4096), 0);
    });
});
