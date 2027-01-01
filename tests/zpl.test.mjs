import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, ftruncateSync, mkdtempSync, openSync, readFileSync, readSync, rmSync, writeSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {guest} from '../exec.mjs';
import {start} from '../boot/start.mjs';

// Exercise the stock utilities, the shell and a fresh kernel on the same
// sparse disk. The guest needs several real pool imports and syncs.
test('stock zpool mounts a writable root that survives a new kernel',
    {skip: !process.env.PI || !process.env.ZPL, timeout: 300000}, async t => {
        const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
        const cpu = wasm('cpu'), boot = wasm('boot');
        const directory = mkdtempSync(join(tmpdir(), 'smartos-zpl-'));
        t.after(() => rmSync(directory, {recursive: true}));
        const image = openSync(process.env.PI, 'r');
        t.after(() => closeSync(image));
        const fd = openSync(join(directory, 'zones.disk'), 'wx+');
        t.after(() => closeSync(fd));
        const disk = {
            size: 2 ** 32, extents: 0,
            async read(off, [b]) {
                assert.equal(readSync(fd, b, 0, b.length, off), b.length);
            },
            async write(off, [b]) {
                assert.equal(writeSync(fd, b, 0, b.length, off), b.length);
                this.extents = 1;
            },
            async flush() {}
        };
        ftruncateSync(fd, disk.size);
        async function run(command) {
            const shell = guest(cpu, undefined, ['/sbin/sh', '-c', command]);
            shell.zvol = shell.mountUsr = true;
            shell.disk = disk;
            const {result} = await start(boot, 128,
                (off, dst) => readSync(image, dst, 0, dst.length, off), {guest: shell});
            assert.deepEqual(result.failures, []);
            assert.equal(result.exitCode, 0, result.output);
            return result.output;
        }
        const initial = await run('zpool create zones c0t0d0 && cat /etc/mnttab && ' +
            'cd /zones && umask 077 && print first >file && print second >>./file && ls -la');
        assert.match(initial, /zones\t\/zones\tzfs\trw\t/);
        assert.match(initial, /-rw-------\s+1 root\s+root\s+13 .* file\n/);
        const restored = await run('cat /zones/file && df -k /zones && cd /zones && ' +
            'zfs unmount zones 2>/dev/null; print busy=$?; cd / && zfs unmount zones && ' +
            'print detached && cat /etc/mnttab && print remount && zfs mount -o ro zones && ' +
            'cat /etc/mnttab && (print blocked >>/zones/file) 2>/dev/null; ' +
            'print readonly=$?; cat /zones/file');
        assert.match(restored, /^first\nsecond\n/);
        assert.match(restored, /zones\s+\d+\s+\d+\s+\d+\s+\d+%\s+\/zones/);
        assert.match(restored, /busy=1\ndetached\n/);
        assert.doesNotMatch(restored.split('detached\n')[1].split('remount\n')[0], /\t\/zones\t/);
        assert.match(restored, /zones\t\/zones\tzfs\tro\t/);
        assert.match(restored, /readonly=[1-9]\d*\n/);
        assert.match(restored, /first\nsecond\n$/);

        // Check the live kernel's access decisions after dropping root.
        const runtime = guest(cpu);
        const page = new Uint8Array(runtime.vm.memory.buffer, Number(runtime.vm.map(4096n, 6)), 4096);
        page.set(new TextEncoder().encode('/zones/file\0/zones\0'));
        runtime.disk = disk;
        runtime.zvol = true;
        runtime.enter = async (sys, files, events, promising) => {
            const call = promising(sys.fileCall);
            assert.equal(await promising(sys.restoreZones)(), 0);
            assert.equal(await call(33, 4096, 6), 0);
            const existing = await call(5, 4096, 0);
            assert.ok(existing >= 3);
            assert.equal(await call(255, 4108, 0), -16); // EBUSY
            assert.equal(await call(5, 4096, 0x501), -17); // O_EXCL
            assert.equal(sys.methodCred(46, 66), 0);
            assert.equal(sys.methodCred(23, 66), 0);
            assert.equal(await call(33, 4096, 4), -13);
            assert.equal(await call(5, 4096, 0), -13);
            assert.equal(await call(5, 4096, 1), -13);
            assert.equal(await call(3, existing, 4352, 13), 13);
            assert.equal(await call(6, existing), 0);
            assert.equal(await call(255, 4108, 0), -1); // EPERM
        };
        await start(boot, 128, (off, dst) => readSync(image, dst, 0, dst.length, off),
            {guest: runtime});
    });
