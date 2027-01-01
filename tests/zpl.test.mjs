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
        if (process.env.RUST_IMGADM) {
            // No relay. Loading the runtime and opening its wake fds must
            // succeed before the offline resolver rejects this import.
            const report = await run('cat /etc/mnttab && imgadm list && ' +
                'imgadm import 2f1dc911-6401-4fa4-8e9d-67ea2e39c271; print import-status=$?');
            assert.match(report, /zones\t\/zones\tzfs\trw\t/);
            assert.match(report, /imgadm import: error \(ENOTFOUND\): getaddrinfo ENOTFOUND\nimport-status=1/);
            assert.doesNotMatch(report, /panicked|EROFS|ENOTSUP/);
        }
        // Force libumem to check frees immediately. The stock libzpool
        // releases empty receive-resume tokens with strfree, so a normal
        // libc strdup here corrupts the allocator on the first stats call.
        const inspector = guest(cpu, undefined, ['/sbin/sh', '-c',
            'UMEM_OPTIONS=nomagazines /sbin/zvolctl --inspect']);
        inspector.zvol = inspector.mountUsr = true;
        inspector.disk = {size: disk.size, read: disk.read};
        let exchanges = 0;
        inspector.exchange = async view => {
            const bytes = view();
            const q = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
            if (exchanges++ === 0) {
                q.setUint32(0, 4, true); // ZQ_OBJSET, zvol/device.h
                q.setUint32(36, 1, true); // include properties
                bytes.set(new TextEncoder().encode('zones\0'), 40);
                return 0;
            }
            assert.equal(q.getUint32(4, true), 0);
            assert.ok(q.getBigUint64(16, true) > 0n);
            return -5; // end the helper exchange
        };
        const checked = await start(boot, 32, (off, dst) =>
            readSync(image, dst, 0, dst.length, off), {guest: inspector});
        assert.deepEqual(checked.result.failures, []);
        assert.equal(checked.result.exitCode, 0, checked.result.output);
        assert.equal(exchanges, 2);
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
            assert.equal(await call(10, 4096), -16); // no premature reclamation
            const root = await call(5, 4108, 0);
            assert.ok(root >= 3);
            page.set(new TextEncoder().encode('one\0two\0'), 64);
            assert.equal(await call(102, root, 4160, 0o700), 0); // mkdirat
            assert.equal(await call(64, root, 4160, root, 4164), 0); // renameat
            assert.equal(await call(65, root, 4164, 1), 0); // unlinkat(AT_REMOVEDIR)
            assert.equal(await call(6, root), 0);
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

        // A directory move changes the parent znode and both directory
        // counts. Reopen all paths on a fresh import before removing them.
        await run('zfs create zones/test && mkdir -p /zones/test/a/b /zones/test/to && ' +
            'cd /zones/test/a/b && print data >note && mv note ../saved && ' +
            'cd .. && rmdir b && print new >next && mv -f next saved && ' +
            'cd .. && mv a to/moved && print root > /zones/saved');
        const tree = await run('cd /zones/test/to/moved && cat saved && cat /zones/saved && ' +
            'cd .. && rmdir moved 2>/dev/null; print nonempty=$?; ' +
            'rm moved/saved && rmdir moved && cd .. && rmdir to && ls -la');
        assert.match(tree, /^new\nroot\nnonempty=[1-9]\d*\n/);
        assert.doesNotMatch(tree, /\s(a|to|moved|saved)\n/);
    });
