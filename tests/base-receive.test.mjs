import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, createReadStream, ftruncateSync, mkdtempSync, openSync, readFileSync,
    readSync, rmSync, writeSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {createGunzip} from 'node:zlib';
import {guest} from '../exec.mjs';
import {inspectPool} from '../boot/inspect.mjs';
import {cachedDisk, start} from '../boot/start.mjs';

// An opt-in test of the actual guest receiver, not the downloader or
// imgadm. Node decompresses the pinned base-64-lts@24.4.1 stream.
test('receive a full SmartOS base image on a disposable pool', {
    skip: !process.env.PI || !process.env.BASE_ZFS, timeout: 1800000
}, async t => {
    const {cpuFactory} = await import('../build/site/boot/jit.mjs');
    const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
    const cpu = await cpuFactory(true, wasm);
    const boot = wasm('boot');
    const pi = openSync(process.env.PI, 'r');
    t.after(() => closeSync(pi));
    const image = cachedDisk((off, len) => {
        const bytes = Buffer.alloc(len);
        return bytes.subarray(0, readSync(pi, bytes, 0, len, off));
    });
    const path = mkdtempSync(join(tmpdir(), 'smartos-base-'));
    const fd = openSync(join(path, 'pool'), 'wx+');
    t.after(() => {
        closeSync(fd);
        rmSync(path, {recursive: true});
    });
    const disk = {
        size: 2 ** 32, extents: 0,
        async read(off, [b]) { assert.equal(readSync(fd, b, 0, b.length, off), b.length); },
        async write(off, [b]) {
            assert.equal(writeSync(fd, b, 0, b.length, off), b.length);
            this.extents = 1;
        },
        async flush() {}
    };
    ftruncateSync(fd, disk.size);
    async function shell(command) {
        const g = guest(cpu, undefined, ['/sbin/sh', '-c', command]);
        g.disk = disk;
        g.zvol = g.mountUsr = true;
        const {result} = await start(boot, 128, image, {guest: g});
        assert.equal(result.exitCode, 0, result.output);
        return result.output;
    }
    await shell('zpool create zones c0t0d0');
    const compressed = createReadStream(process.env.BASE_ZFS);
    const stream = compressed.pipe(createGunzip({chunkSize: 65536}));
    compressed.on('error', error => stream.destroy(error));
    t.after(() => compressed.destroy());
    const source = stream[Symbol.asyncIterator]();
    let buffered = Buffer.alloc(0);
    async function take(n) {
        while (buffered.length < n) {
            const item = await source.next();
            if (item.done) break;
            buffered = Buffer.concat([buffered, item.value]);
        }
        const chunk = buffered.subarray(0, n);
        buffered = buffered.subarray(chunk.length);
        return chunk;
    }

    // zvol/device.h. Pass only the header that libzfs_core normally
    // consumes. Every subsequent read is requested by dmu_recv_stream.
    const header = await take(312);
    const guid = 12569885133236075998n;
    assert.equal(header.readBigUInt64LE(40), guid);
    const q = Buffer.alloc(704 + 65536);
    q.writeUInt32LE(0x80000000 + 51);
    q.writeBigUInt64LE(312n, 16);
    q.write('zones/base@snap89562\0', 40);
    q.set(header, 704);
    const owner = guest(cpu);
    owner.disk = disk;
    const pool = inspectPool(owner, g => start(boot, 32, image, {guest: g}), true);
    try {
        const view = () => q;
        assert.equal(await pool.query(view), 0);
        while (q.readUInt32LE() === 52) {
            const chunk = await take(65536);
            assert.ok(chunk.length, 'unexpected EOF');
            q.writeUInt32LE(0x80000000 + 52);
            q.writeBigUInt64LE(BigInt(chunk.length), 16);
            q.set(chunk, 704);
            assert.equal(pool.needsExport(view), false);
            assert.equal(await pool.query(view), 0);
        }
        assert.equal(q.readUInt32LE(4), 0);
        assert.equal(owner.receiveBytes + header.length, 826866048);
        assert.equal((await take(1)).length, 0);
    } finally {
        await pool.close();
    }
    const result = await shell('zfs get -Hp -o value guid zones/base@snap89562');
    assert.equal(result.trim(), String(guid));
    assert.equal((await shell('zfs get -Hp -o value version zones/base')).trim(), '5');
    await shell('zfs clone zones/base@snap89562 zones/readback');
    // A new guest reopens the disk and must enforce read-only access.
    const mounts = await shell('cat /etc/mnttab');
    assert.match(mounts, /^zones\/readback\s+\/zones\/readback\s+zfs\s+ro\s/m);
    assert.equal((await shell('readlink /zones/readback/root/bin')).trim(), './usr/bin');
    assert.equal((await shell('readlink /zones/readback/root/etc/hosts')).trim(), 'inet/hosts');
    assert.equal((await shell('readlink /zones/readback/root/etc/release || echo regular')).trim(), 'regular');
    const root = '/zones/readback/root';
    const hosts = await shell('cat ' + root + '/etc/hosts');
    assert.match(hosts, /127\.0\.0\.1\s+localhost/);
    // The zone's /usr is empty. A dangling link must not use the guest's /usr.
    await shell('cd ' + root + ' && test -f etc/hosts && test -L etc/hosts && ' +
        'test -L bin && test ! -e bin && test -f etc/sfw/openssl/openssl.cnf');
    assert.match(await shell('echo unsafe >' + root + '/etc/hosts || echo refused'), /Read-only file system/);
    assert.equal(await shell('cat ' + root + '/etc/hosts'), hosts);
    for (const path of ['opt/local/bin/wc', 'var/ld/64/../../../../../etc/passwd'])
        assert.match(await shell('cat ' + root + '/' + path + ' || echo refused'), /Cross-device link/);
    const loop = root + '/var/ld/' + '64/../'.repeat(20) + '64/.';
    assert.match(await shell('ls -d ' + loop + ' || echo refused'), /MAXSYMLINKS/);
    const release = 'cat /zones/readback/root/etc/release';
    assert.match(await shell(release), /SmartOS x86_64/);
    assert.match(await shell('echo unsafe >/zones/readback/bad || echo refused'), /Read-only file system/);
    assert.match(await shell(release), /SmartOS x86_64/);

    // Only an explicit rw mount of a clone allows single-block appends.
    const file = root + '/etc/hosts';
    const mount = 'zfs unmount zones/readback && zfs mount -o rw zones/readback && ';
    const before = '/zones/readback/.zfs/snapshot/before/root/etc/inet/hosts';
    await shell('zfs snapshot zones/readback@before');
    const entry = '192.0.2.11 testclone';
    await shell(mount + 'echo "' + entry + '" >>' + file);
    // The next kernel sees the update but the write opt-in has expired.
    const saved = hosts + entry + '\n';
    assert.equal(await shell('cat ' + file), saved);
    assert.match(await shell('echo unsafe >>' + file + ' || echo refused'), /Read-only file system/);
    const refused = await shell(mount + 'cd ' + root + ' || exit 1\n' + [
        'echo unsafe >etc/hosts', 'echo unsafe >>new', 'echo unsafe >>etc/resolv.conf',
        'echo unsafe >>' + before, 'cat etc/passwd >>etc/hosts', 'rm etc/hosts'
    ].map(cmd => '(' + cmd + ') && exit 1 || echo refused').join('\n'));
    assert.equal(refused.match(/^refused$/gm)?.length, 6, refused);
    assert.match(refused, /Operation not supported/);
    assert.match(refused, /File too large/);
    assert.equal(await shell('cat ' + file), saved);
    // A positioned write preserves the following bytes and the file length.
    const offset = Buffer.byteLength(hosts) + entry.indexOf('11');
    const patch = 'printf 99 | dd of=' + file + ' bs=1 conv=notrunc seek=';
    await shell(mount + patch + offset);
    const edited = hosts + entry.replace('11', '99') + '\n';
    assert.equal(await shell('cat ' + file), edited);
    assert.match(await shell(mount + patch + Buffer.byteLength(edited) + ' || echo refused'), /refused/);
    assert.equal(await shell('cat ' + file), edited);
    assert.equal(await shell('cat ' + before), hosts);
    await shell('zfs clone zones/base@snap89562 zones/original');
    assert.equal(await shell('cat /zones/original/root/etc/hosts'), hosts);
});
