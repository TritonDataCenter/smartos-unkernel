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

test('the guest cat and wc pipeline preserves a multi-page file twice through three stages', pi, async () => {
    const path = '/usr/bin/sysinfo';
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        `/usr/bin/wc -c < ${path}; /usr/bin/cat ${path} ${path} | /usr/bin/cat | /usr/bin/wc -c`]);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.deepEqual(result.failures, []);
    const [size, piped] = result.output.trim().split(/\s+/).map(Number);
    assert.ok(size > 4096 && piped === size * 2, result.output);
});

test('pipe preserves bytes across wrap, atomic writes, copy faults and final close', pi, async () => {
    const {vm} = guest(cpu);
    const base = 4096;
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(BigInt(base), 6)), 4096);
    vm.map(8192n, 6);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    await run({vm, enter({fileCall: file, pollFiles: poll}) {
        assert.equal(file(42, base, 0), 0);
        const a = data.getUint32(0, true), b = data.getUint32(4, true);
        assert.equal(file(118, a, 6), 5120); // fpathconf(_PC_PIPE_BUF)
        const writable = () => {
            data.setInt32(0, a, true);
            data.setInt16(4, 4, true); // POLLOUT
            return poll(base, 1, 1);
        };
        assert.equal(writable(), 1);
        // The first half fits in guest memory, but neither half should commit.
        page.fill(0xaa);
        for (let i = 0; i < 4; i++) assert.equal(file(4, a, base, 4094), 4094);
        assert.equal(file(4, a, 12288 - 8, 16), -14);
        page.fill(0xbb);
        assert.equal(file(4, a, base, 16), 16);
        for (let i = 0; i < 4; i++) assert.equal(file(3, b, base, 4094), 4094);
        assert.equal(file(3, b, 12288 - 8, 16), -14);
        assert.equal(file(3, b, base, 16), 16);
        assert.ok(page.slice(0, 16).every(byte => byte === 0xbb));

        for (let i = 0; i < 256; i++) {
            page.fill(i);
            assert.equal(file(4, a, base, 4096), 4096);
        }
        assert.equal(writable(), 0);
        assert.equal(file(4, a, base, 1), -11);
        assert.equal(file(3, b, base, 4096), 4096);
        assert.ok(page.every(byte => byte === 0));
        assert.equal(writable(), 1);
        page.fill(0xab);
        assert.equal(file(4, a, base, 5120), -11); // illumos PIPE_BUF
        assert.equal(file(4, a, base, 5121), 4096);
        assert.equal(file(6, a), 0);
        for (let i = 1; i <= 256; i++) {
            assert.equal(file(3, b, base, 4096), 4096);
            assert.ok(page.every(byte => byte === (i === 256 ? 0xab : i)));
        }
        assert.equal(file(3, b, base, 1), 0);
        assert.equal(file(6, b), 0);
        assert.equal(file(42, base, 0), 0);
        assert.equal(file(3, data.getUint32(4, true), base, 1), -11);
    }});
});
