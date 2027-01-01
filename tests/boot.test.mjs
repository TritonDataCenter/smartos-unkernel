import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openAsBlob, openSync, readSync, readFileSync} from 'node:fs';
import {start, formatBoot, cachedDisk} from '../boot/start.mjs';
import {openArchive} from '../archive.mjs';

const module = new WebAssembly.Module(readFileSync('build/boot.wasm'));

const noUser = {random: () => -14, reg32: () => 0, segment() { assert.fail('unexpected mapping'); }, load8: () => -1, store: () => -1};
const rawClock = {block: assert.fail, tcp: () => 0, enter() { assert.fail('unexpected guest'); }, now: () => 0n, seconds: () => 0n, wallMillis: () => 0n, idle() { assert.fail('unexpected idle'); }};

test('early startup imports only the expected host and user interfaces', () => {
    const imports = WebAssembly.Module.imports(module).map(x => x.module + '.' + x.name);
    assert.deepEqual(imports.sort(), ['host.block', 'host.enter', 'host.idle', 'host.now', 'host.park', 'host.read',
        'host.report', 'host.seconds', 'host.stop', 'host.tcp', 'host.wallMillis', 'user.load8', 'user.random', 'user.reg32', 'user.segment', 'user.store']);
});

test('fresh instances run main and initialize independent kernel heaps', async () => {
    for (const mib of [4, 16, 32, 4]) {
        const {events, files} = await start(module, mib);
        assert.equal(files.size, 0);
        assert.deepEqual(events.slice(0, 3), [[1, 0, 1], [2, 0, 1], [3, mib * 256, mib * 1048576]]);
        assert.equal(events.length, 14);
        assert.equal(events[3][0], 4);
        assert.equal(events[3][1], 66);
        assert.ok(events[3][2] > 0 && events[3][2] < mib * 1048576);
        assert.deepEqual(events[4], [5, 110, 0]);
        assert.match(formatBoot(events), /illumos main → startup/);
    }
});

test('heap defaults to 128 MiB and reports full byte counts through 8 GiB', async () => {
    assert.deepEqual((await start(module)).events[2], [3, 32768, 134217728]);
    for (const mib of [256, 512, 1024, 2048, 4096, 8192])
        assert.deepEqual((await start(module, mib)).events[2], [3, mib * 256, mib * 1048576]);
});

test('each instance resumes the same two kthreads, then drains the queue', async () => {
    const runs = await Promise.all([start(module, 4), start(module, 16)]);
    for (const {events} of runs) {
        assert.deepEqual(events.slice(5).filter(e => e[0] === 8 || e[0] === 9), [
            [8, 0, 1], [8, 1, 0], [8, 0, 1], [8, 1, 0], [8, 0, 1], [8, 1, 0], [9, 6, 0]
        ]);
        assert.match(formatBoot(events), /6 context switches · 0 queued/);
    }
});

test('signal cancels the first deadline and early timer delivery retries the remainder', async () => {
    const waits = [];
    let ms = 0;
    const clock = {
        now: () => ms,
        async idle(ns) {
            waits.push(ns);
            ms += waits.length === 1 ? 4 : 6;
        }
    };
    const {events} = await start(module, 4, undefined, {clock});
    assert.deepEqual(waits, [10000000n, 6000000n]);
    assert.deepEqual(events.filter(([stage]) => stage >= 10), [[10, 1, 6000], [11, 1, 10]]);
    assert.deepEqual(events.at(-1), [9, 6, 0]);
});

test('worker exceptions reach the suspended boot thread', async () => {
    const failure = new Error('disk offline');
    await assert.rejects(start(module, 16, () => { throw failure; }), e => e === failure);
    assert.deepEqual((await start(module)).events.at(-1), [9, 6, 0]);
});

test('returning immediately on the outgoing stack fails the resume checks', () => {
    const calls = [];
    const {exports: kernel} = new WebAssembly.Instance(module, {user: noUser, host: {
        ...rawClock,
        park(...args) { calls.push(args); },
        read() { assert.fail('unexpected disk read'); },
        report() {},
        stop() { assert.fail('unexpected halt'); }
    }});
    assert.throws(() => kernel.boot(16, 0), WebAssembly.RuntimeError);
    assert.deepEqual(calls, [[0, 1, 0]]);
});

test('a bad heap request cannot report a successful halt', async () => {
    for (const size of [0, 3, 8193, 4.5]) await assert.rejects(start(module, size), RangeError);
    const {exports: kernel} = new WebAssembly.Instance(module, {user: noUser, host: {
        ...rawClock,
        park() { assert.fail('unexpected context switch'); },
        read() { assert.fail('unexpected disk read'); },
        report() {},
        stop() { assert.fail('unexpected halt'); }
    }});
    assert.throws(() => kernel.boot(0), WebAssembly.RuntimeError);
    assert.throws(() => kernel.boot(16), WebAssembly.RuntimeError);
});

test('the boot reader aborts on a short block or a non-UFS image', async () => {
    await assert.rejects(start(module, 16, () => 0), /Short read/);
    await assert.rejects(start(module, 16, (_, dst) => dst.fill(0).length),
        WebAssembly.RuntimeError);
});

test('boot_ufs reads both PI executables byte for byte', {skip: !process.env.PI}, async () => {
    const blob = await openAsBlob(process.env.PI);
    const reference = await openArchive(blob);
    const fd = openSync(process.env.PI, 'r');
    let total = 0;
    try {
        const {events, files} = await start(module, 16, (offset, dst) => {
            total += dst.length;
            return readSync(fd, dst, 0, dst.length, offset);
        });
        assert.deepEqual(events.slice(5).map(e => e[0]), [8, 8, 8, 10, 8, 8, 11, 6, 7, 8, 9]);
        assert.deepEqual(events[10], [8, 0, 1]);
        assert.deepEqual(events[14], [8, 1, 0]);
        assert.deepEqual(events.at(-1), [9, 6, 0]);
        assert.deepEqual([...files.keys()], ['/sbin/init', '/lib/ld.so.1']);
        for (const [path, bytes] of files)
            assert.deepEqual(bytes, await reference(path));
        assert.ok(total < blob.size);
    } finally {
        closeSync(fd);
    }
});

test('worker archive cache preserves chunk boundaries, eviction and short reads', () => {
    const calls = [];
    const data = new Uint8Array(131073);
    data.set([1, 2, 3, 4], 65534);
    const read = cachedDisk((offset, size) => {
        calls.push(offset);
        return data.slice(offset, offset + size);
    }, 2);
    const out = new Uint8Array(4);
    assert.equal(read(65534, out), 4);
    assert.deepEqual([...out], [1, 2, 3, 4]);
    assert.equal(read(65534, out), 4);
    assert.equal(read(131072, out), 1);
    assert.equal(read(0, out), 4);
    assert.deepEqual(calls, [0, 65536, 131072, 0]);
});
