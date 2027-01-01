import test from 'node:test';
import {relay} from './wisp-fixture.mjs';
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
        async function run(command, network, inspect) {
            const shell = guest(cpu, undefined, ['/sbin/sh', '-c', command]);
            shell.zvol = shell.mountUsr = true;
            shell.disk = disk;
            shell.network = network;
            shell.multi = true; // standalone console mounts /var/run
            const {result} = await start(boot, 128,
                (off, dst) => readSync(image, dst, 0, dst.length, off), {guest: shell});
            assert.deepEqual(result.failures, []);
            assert.equal(result.exitCode, 0, result.output);
            inspect?.(result);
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

            // Run the real Wisp client behind a WebSocket double. Defer
            // the reply until the worker actually yields in DP_POLL.
            const {client, ws, ready} = relay(t);
            ws.packet(3, 0, 8, 0, 0, 0);
            await ready;
            const uuid = '2f1dc911-6401-4fa4-8e9d-67ea2e39c271';
            const manifest = JSON.stringify({v: 2, uuid, type: 'zone-dataset',
                name: 'fixture', version: '1.0.0', state: 'active', os: 'smartos',
                files: [{compression: 'none', size: 1, sha1: '11f6ad8ec52a2984abaafd7c3b516503785c2072'}]});
            const paths = [], pending = new Map();
            ws.send = bytes => {
                ws.frames.push(bytes);
                if (bytes[0] !== 2) return;
                const id = bytes[1];
                const request = (pending.get(id) ?? '') + new TextDecoder().decode(bytes.subarray(5));
                pending.set(id, request);
                if (!request.endsWith('\r\n\r\n')) return;
                const path = request.split('\r\n')[0];
                paths.push(path);
                const file = path.endsWith('/file HTTP/1.1');
                const type = file ? 'application/octet-stream' : 'application/json';
                const body = file ? 'x' : manifest; // correct size and digest, deliberately no ZFS stream
                setTimeout(() => {
                    ws.packet(2, id, ...Buffer.from('HTTP/1.1 200 OK\r\nContent-Type: ' + type +
                        '\r\nConnection: close\r\nContent-Length: ' + body.length + '\r\n\r\n' + body));
                }, 20);
            };
            const online = await run('cat /etc/mnttab && imgadm import -S http://images.example.test:8080 ' +
                uuid + '; print import-status=$?; test -d /var/imgadm/images && ' +
                'test ! -e /var/imgadm/images/zones-' + uuid + '.json && print metadata-clean', client,
                ({execs}) => assert.ok(execs.some(({name, argv}) => name === '/usr/sbin/zfs' &&
                    argv[1] === 'create' && argv.includes('canmount=noauto') &&
                    argv.some(arg => /^quota=\d+$/.test(arg)) && argv.at(-1) === 'zones/' + uuid + '-partial')));
            assert.match(online, /zones\t\/zones\tzfs\trw\t/);
            assert.deepEqual([...ws.frames[0].slice(0, 8)], [1, 1, 0, 0, 0, 1, 144, 31]);
            assert.equal(new TextDecoder().decode(ws.frames[0].slice(8)), 'images.example.test');
            assert.match(online, /swap\t\/var\/run\ttmpfs\trw\t/);
            assert.deepEqual(paths, ['GET /images/' + uuid + ' HTTP/1.1',
                'GET /images/' + uuid + '/file HTTP/1.1'], online);
            assert.ok(online.includes('Importing ' + uuid + ' (fixture@1.0.0)'), online);
            assert.ok(online.includes('Downloaded image ' + uuid + ' (1.0 B)'), online);
            assert.match(online, /Stderr from zfs receive: cannot receive: failed to read from stream/);
            assert.match(online, /zfs receive error while importing: exit code 1/);
            assert.match(online, /import-status=1\nmetadata-clean\n/);
            assert.doesNotMatch(online, /panicked|command stopped|error acquiring lock|error saving image manifest/);
            assert.doesNotMatch(online, /error destroying partial dataset/);

            // A cold import must allow reusing the exact holder name.
            // Once nonempty it must survive another destroy request.
            const holder = 'zones/' + uuid + '-partial';
            const cleanup = await run('zfs list -H -o name zones && ' +
                'zfs create -o canmount=noauto -o quota=64m ' + holder + ' && ' +
                'zfs mount ' + holder + ' && print keep >/' + holder + '/file && ' +
                'zfs unmount ' + holder + ' && ' +
                'zfs destroy -r ' + holder + ' 2>/dev/null; print nonempty=$?; ' +
                'zfs mount ' + holder + ' && cat /' + holder + '/file');
            assert.match(cleanup, /^zones\nnonempty=[1-9]\d*\nkeep\n$/);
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
            page.set(new TextEncoder().encode('/var/imgadm\0'), 64);
            assert.equal(await call(79, 4160), -16); // protect the mounted image cache parent
            assert.equal(await call(33, 4096, 6), 0);
            const existing = await call(5, 4096, 0);
            assert.ok(existing >= 3);
            assert.equal(await call(93, existing, 0o4600), -48); // unsupported special bits
            assert.equal(await call(93, existing, 0o700), 0); // fchmod
            assert.equal(await call(93, existing, 0o600), 0);
            assert.equal(await call(255, 4108, 0), -16); // EBUSY
            assert.equal(await call(10, 4096), -16); // no premature reclamation
            const root = await call(5, 4108, 0);
            assert.ok(root >= 3);
            page.set(new TextEncoder().encode('one\0two\0'), 64);
            assert.equal(await call(102, root, 4160, 0o700), 0); // mkdirat
            assert.equal(await call(7, root, 4160, root, 4164, 0), -1); // no directory links
            assert.equal(await call(64, root, 4160, root, 4164), 0); // renameat
            assert.equal(await call(65, root, 4164, 1), 0); // unlinkat(AT_REMOVEDIR)
            page.set(new TextEncoder().encode('file\0alias\0/zones/other\0'), 64);
            assert.equal(await call(7, root, 4160, root, 4165, 1), -22); // invalid flags
            assert.equal(await call(7, root, 4160, root, 4165, 0), 0); // linkat
            assert.equal(await call(7, root, 4160, root, 4165, 0), -17); // EEXIST
            assert.equal(await call(65, root, 4165, 0), 0); // file still open
            assert.equal(await call(6, root), 0);
            assert.equal(await call(5, 4096, 0x501), -17); // O_EXCL
            // No generic delete, nested targets or snapshots.
            runtime.vm.map(8192n, 6);
            runtime.vm.map(12288n, 6);
            page.set(new TextEncoder().encode('/dev/zfs\0'), 256);
            const control = await call(5, 4352, 2);
            assert.ok(control >= 3);
            const holder = 'zones/2f1dc911-6401-4fa4-8e9d-67ea2e39c271-partial';
            for (const name of ['zones', 'zones/test', holder + 'X', holder + '/image',
                holder + '@snap', holder.replace('2f', '2F'), holder.replace('-', '_')]) {
                page.set(new TextEncoder().encode(name + '\0'), 512);
                assert.equal(await call(54, control, 0x5a18, 4608), -48, name);
            }
            page.set(new TextEncoder().encode(holder + '\0'), 512);
            assert.equal(sys.methodCred(46, 66), 0);
            assert.equal(sys.methodCred(23, 66), 0);
            assert.equal(await call(54, control, 0x5a18, 4608), -1); // EPERM
            assert.equal(await call(6, control), 0);
            assert.equal(await call(93, existing, 0o644), -1); // descriptor inherited after dropping root
            assert.equal(await call(9, 4096, 4171), -13);
            assert.equal(await call(33, 4096, 4), -13);
            assert.equal(await call(5, 4096, 0), -13);
            assert.equal(await call(5, 4096, 1), -13);
            assert.equal(await call(3, existing, 4352, 13), 13);
            assert.equal(await call(6, existing), 0);
            assert.equal(await call(255, 4108, 0), -1); // EPERM
        };
        await start(boot, 128, (off, dst) => readSync(image, dst, 0, dst.length, off),
            {guest: runtime});

        // The Rust image installer creates a quota-limited staging filesystem.
        // Validate both DMU accounting and mount policy on a new kernel.
        await run('zfs create -o canmount=noauto -o quota=3697202791 zones/stage');
        const manual = await run('zfs get -Hp -o value canmount,quota,mounted zones/stage && ' +
            'zfs mount zones/stage && print stored >/zones/stage/test');
        assert.equal(manual, 'noauto\n3697202791\nno\n');
        const skipped = await run('zfs get -Hp -o value mounted zones/stage && ' +
            'zfs mount zones/stage && cat /zones/stage/test');
        assert.equal(skipped, 'no\nstored\n');
        const refused = await run('zfs create -o quota=1 zones/tootiny 2>/dev/null; print tiny=$?; ' +
            'zfs create -o compression=lz4 -o quota=1m zones/reject 2>/dev/null; print unsupported=$?; ' +
            'zfs list -H -o name');
        assert.match(refused, /^tiny=[1-9]\d*\nunsupported=[1-9]\d*\n/);
        assert.doesNotMatch(refused, /zones\/(tootiny|reject)/);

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

        // One znode, two names. Replacing a name in another directory
        // must preserve the original contents under the surviving name.
        const linked = await run('cd /zones/test && mkdir links && print one >file && ' +
            'ln file links/alias && print two >>links/alias && ls -li file links/alias && ' +
            'print new >next && mv -f next file');
        assert.match(linked, /^\s*(\d+) -\S+\s+2 .* file\n\s*\1 -\S+\s+2 .* links\/alias\n$/);
        const kept = await run('cd /zones/test && cat file links/alias && ' +
            'ln links/alias /zones/other 2>/dev/null; print cross=$?; ' +
            'ls -li links/alias && rm file links/alias && rmdir links');
        assert.match(kept, /^new\none\ntwo\ncross=[1-9]\d*\n\s*\d+ -\S+\s+1 .* links\/alias\n$/);

        if (process.env.RUST_IMGADM) {
            // The failed import removed its metadata. A cache entry alone
            // must still be insufficient for the real client to see an image.
            const uuid = '2f1dc911-6401-4fa4-8e9d-67ea2e39c271';
            const name = 'zones-' + uuid + '.json';
            const info = {manifest: {v: 2, uuid, name: 'disk-cache', version: '1.0.0',
                os: 'smartos', type: 'zone-dataset'}, zpool: 'zones'};
            const stale = await run('test ! -e /var/imgadm/images/' + name + ' && ' +
                'print volatile >/var/imgadm/imgadm.conf.test && cd /var/imgadm/images && ' +
                "print '" + JSON.stringify(info) + "' >.temp && mv .temp " + name +
                ' && cd / && imgadm list && imgadm get ' + uuid + '; print status=$?');
            assert.match(stale, /^imgadm get: error \(ImageNotInstalled\).*?\nstatus=3\n$/);
            await run('zfs create zones/' + uuid + ' && zfs snapshot zones/' + uuid + '@final');

            // Each run has a fresh kernel. Only the sparse data disk survives.
            const report = await run('test ! -e /var/imgadm/imgadm.conf.test && ' +
                'ls /var/imgadm && imgadm list && imgadm get ' + uuid);
            assert.match(report, /^images\nUUID\s+NAME/);
            assert.match(report, new RegExp(uuid + '\\s+disk-cache\\s+1\\.0\\.0\\s+smartos'));
            assert.deepEqual(JSON.parse(report.slice(report.indexOf('{'))), info);
        }
    });
