import test from 'node:test';
import assert from 'node:assert/strict';
import {openSync, closeSync, readSync, readFileSync} from 'node:fs';
import {guest} from '../exec.mjs';
import {start} from '../boot/start.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));

test('stock amd64 zdb reads all four labels and rejects an empty disk', {skip: !process.env.PI}, async () => {
    const reads = [], size = 2 ** 32, chunk = 65536;
    const runtime = guest(wasm('cpu'), undefined, ['/sbin/sh', '-c',
        'zdb -l /dev/dsk/c0t0d0; print status=$?']);
    runtime.mountUsr = true;
    runtime.disk = {
        size,
        async read(off, [bytes]) {
            reads.push([off, bytes.length]);
            bytes.fill(0);
        },
        async write() { assert.fail('zdb must leave this disk untouched'); },
        async flush() {}
    };
    const fd = openSync(process.env.PI, 'r');
    try {
        const {result} = await start(wasm('boot'), 128,
            (off, dst) => readSync(fd, dst, 0, dst.length, off), {guest: runtime});
        assert.deepEqual(result.failures, []);
        assert.match(result.output, /status=2\n/);
        for (let i = 0; i < 4; i++)
            assert.ok(result.output.includes('failed to unpack label ' + i));
        assert.deepEqual(reads, Array.from({length: 16}, (_, i) =>
            [i < 8 ? i * chunk : size - (16 - i) * chunk, chunk]));
    } finally {
        closeSync(fd);
    }
});

test('ZFS inspection refuses an unrecognized disk without writing it', {skip: !process.env.PI}, async () => {
    let reads = 0, writes = 0;
    const runtime = guest(wasm('cpu'), undefined, ['/sbin/sh', '-c',
        'zpool status; zpool create -f zones c0t0d0; print create=$?; zvolctl create; print status=$?']);
    runtime.mountUsr = true;
    runtime.zvol = true;
    runtime.disk = {
        size: 2 ** 32, extents: 1,
        async read(off, [bytes]) {
            reads++;
            bytes.fill(0x5a);
        },
        async write() { writes++; },
        async flush() {}
    };
    const fd = openSync(process.env.PI, 'r');
    try {
        const {result} = await start(wasm('boot'), 128,
            (off, dst) => readSync(fd, dst, 0, dst.length, off), {guest: runtime});
        assert.deepEqual(result.failures, []);
        assert.match(result.output, /failed to read pool configuration: I\/O error/);
        assert.match(result.output, /create=1\n/);
        assert.match(result.output, /Creation refused\.\nstatus=1\n/);
        assert.ok(reads > 0);
        assert.equal(writes, 0);
    } finally {
        closeSync(fd);
    }
});
