import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openAsBlob, openSync, readSync, readFileSync} from 'node:fs';
import {start, formatBoot} from '../boot/start.mjs';
import {openArchive} from '../archive.mjs';

const module = new WebAssembly.Module(readFileSync('build/boot.wasm'));

test('early startup imports only block reads, reporting and halt', () => {
    const imports = WebAssembly.Module.imports(module).map(x => x.module + '.' + x.name);
    assert.deepEqual(imports.sort(), ['host.read', 'host.report', 'host.stop']);
});

test('fresh instances run main and initialize independent kernel heaps', () => {
    for (const mib of [4, 16, 32, 4]) {
        const {events, files} = start(module, mib);
        assert.equal(files.size, 0);
        assert.deepEqual(events.slice(0, 3), [[1, 0, 1], [2, 0, 1], [3, mib * 256, mib * 1048576]]);
        assert.equal(events.length, 5);
        assert.equal(events[3][0], 4);
        assert.equal(events[3][1], 66);
        assert.ok(events[3][2] > 0 && events[3][2] < mib * 1048576);
        assert.deepEqual(events[4], [5, 110, 0]);
        assert.match(formatBoot(events), /illumos main → startup/);
    }
});

test('a bad heap request cannot report a successful halt', () => {
    for (const size of [0, 3, 129, 4.5]) assert.throws(() => start(module, size), RangeError);
    const {exports: kernel} = new WebAssembly.Instance(module, {host: {
        read() { assert.fail('unexpected disk read'); }, report() {}, stop() { assert.fail('unexpected halt'); }
    }});
    assert.throws(() => kernel.boot(0), WebAssembly.RuntimeError);
    assert.throws(() => kernel.boot(16), WebAssembly.RuntimeError);
});

test('the boot reader aborts on a short block or a non-UFS image', () => {
    assert.throws(() => start(module, 16, () => 0), /Short read/);
    assert.throws(() => start(module, 16, (_, dst) => dst.fill(0).length),
        WebAssembly.RuntimeError);
});

test('boot_ufs reads both PI executables byte for byte', {skip: !process.env.PI}, async () => {
    const blob = await openAsBlob(process.env.PI);
    const reference = await openArchive(blob);
    const fd = openSync(process.env.PI, 'r');
    let total = 0;
    try {
        const {events, files} = start(module, 16, (offset, dst) => {
            total += dst.length;
            return readSync(fd, dst, 0, dst.length, offset);
        });
        assert.deepEqual(events.slice(5).map(e => e[0]), [6, 7]);
        assert.deepEqual([...files.keys()], ['/sbin/init', '/lib/ld.so.1']);
        for (const [path, bytes] of files)
            assert.deepEqual(bytes, await reference(path));
        assert.ok(total < blob.size);
    } finally {
        closeSync(fd);
    }
});
