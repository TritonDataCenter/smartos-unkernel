import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, ftruncateSync, mkdtempSync, openSync, readFileSync, readSync, rmSync, writeSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {guest} from '../exec.mjs';
import {cachedDisk, start} from '../boot/start.mjs';
import {relay} from './wisp-fixture.mjs';

const uuid = '3ddca7c5-69f6-4de7-9a5d-b280954bfa19';
const dataset = 'zones/' + uuid;
const options = {skip: !process.env.PI || !process.env.ZPL || !process.env.RUST_IMGADM, timeout: 180000};

// Real Wisp framing on a local WebSocket double. Only the two fixture
// requests are allowed. Keep compressed data binary across the HTTP reply.
async function imageSource(t, info, sendFile) {
    const manifest = Buffer.from(JSON.stringify(info));
    const {client, ws, ready} = relay(t);
    ws.packet(3, 0, 8, 0, 0, 0);
    await ready;
    const pending = new Map(), requests = [];
    ws.send = bytes => {
        if (bytes[0] === 1) {
            assert.equal(new TextDecoder().decode(bytes.subarray(8)), 'images.example.test');
            return;
        }
        if (bytes[0] !== 2) return;
        const id = bytes[1];
        const request = (pending.get(id) ?? '') + new TextDecoder().decode(bytes.subarray(5));
        pending.set(id, request);
        if (!request.endsWith('\r\n\r\n')) return;
        pending.delete(id);
        const file = requests.length === 1;
        const path = 'GET /images/' + info.uuid + (file ? '/file' : '') + ' HTTP/1.1';
        assert.equal(request.split('\r\n')[0], path);
        requests.push(path);
        const type = file ? 'application/octet-stream' : 'application/json';
        const length = file ? info.files[0].size : manifest.length;
        const headers = Buffer.from('HTTP/1.1 200 OK\r\nContent-Type: ' + type +
            '\r\nConnection: close\r\nContent-Length: ' + length + '\r\n\r\n');
        const timer = setTimeout(() => {
            if (file) sendFile(ws, client, id, headers);
            else ws.packet(2, id, ...headers, ...manifest);
        }, 10);
        t.after(() => clearTimeout(timer));
    };
    return {client, requests};
}

async function machine(t, heap = 128) {
    const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
    const boot = wasm('boot');
    const cpu = heap === 128 ? wasm('cpu') :
        await (await import('../build/site/boot/jit.mjs')).cpuFactory(true, wasm);
    const dir = mkdtempSync(join(tmpdir(), 'smartos-imgadm-'));
    t.after(() => rmSync(dir, {recursive: true}));
    const image = openSync(process.env.PI, 'r');
    t.after(() => closeSync(image));
    const archive = cachedDisk((off, len) => {
        const buf = Buffer.alloc(len);
        return buf.subarray(0, readSync(image, buf, 0, len, off));
    });
    const fd = openSync(join(dir, 'zones.disk'), 'wx+');
    t.after(() => closeSync(fd));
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
    return async (command, network, prepare) => {
        const shell = guest(cpu, undefined, ['/sbin/sh', '-c', command]);
        shell.zvol = shell.mountUsr = shell.multi = true;
        shell.disk = disk;
        shell.network = network;
        prepare?.(shell);
        const {result} = await start(boot, heap, archive, {guest: shell});
        assert.deepEqual(result.failures, [], result.output);
        assert.equal(result.exitCode, 0, result.output);
        return result.output;
    };
}

for (const [file, sha1, checksum] of [
    ['source-before.zfs.gz.b64', '080154766c02d3518e374bb3e6b97ed229fa7549', '1593938352 8'],
    // The second filesystem exceeds both the 256 KiB child socket and 1 MiB pipe.
    ['large.zfs.gz.b64', 'b20f404978577b4a2b4bce495e8c7dab939aff62', '52193529 1212416']
]) {
    test('Rust imgadm imports ' + file + ' over Wisp and reopens it offline', options, async t => {
        const run = await machine(t);
        const data = Buffer.from(readFileSync(new URL(file, import.meta.url), 'utf8'), 'base64');
        const info = {
            v: 2, uuid, owner: '00000000-0000-0000-0000-000000000000',
            name: 'fixture', version: '1.0.0', state: 'active', os: 'smartos',
            type: 'zone-dataset', public: true, disabled: false,
            files: [{compression: 'gzip', size: data.length, sha1}]
        };
        const {client, requests} = await imageSource(t, info,
            (ws, client, id, headers) => ws.packet(2, id, ...headers, ...data));
        const output = await run('zpool create zones c0t0d0 && ' +
            'imgadm import -S http://images.example.test:8080 ' + uuid +
            ' && zfs list -Hrt all -o name zones', client);
        assert.equal(requests.length, 2);
        assert.ok(output.includes('Downloaded image ' + uuid), output);
        assert.ok(output.includes(dataset + '@final\n'), output);
        assert.ok(!output.includes(dataset + '-partial'), output);

        // A fresh worker has no relay or in-memory manifest.
        const cold = await run('zfs clone ' + dataset + '@final zones/check && ' +
            'cksum /zones/check/test && imgadm list && imgadm get ' + uuid);
        assert.ok(cold.includes(checksum + ' /zones/check/test'), cold);
        assert.match(cold, new RegExp(uuid + '\\s+fixture\\s+1\\.0\\.0\\s+smartos'));
        const saved = JSON.parse(cold.slice(cold.indexOf('{')));
        assert.equal(saved.zpool, 'zones');
        assert.equal(saved.manifest.uuid, uuid);
        assert.equal(saved.manifest.files[0].sha1, sha1);
    });
}

// Pulse four frames at a time so the test source cannot overrun Wisp's
// bounded input ring. A peek does not drain the queue or trigger a refill.
function sendBase(t, fd, size) {
    return (ws, client, id, headers) => {
        let offset = 0, queued = headers.length, timer;
        t.after(() => clearTimeout(timer));
        function refill() {
            for (let i = 0; i < 4 && offset < size; i++) {
                const n = Math.min(65536, size - offset);
                const frame = new Uint8Array(n + 5);
                frame.set([2, id]);
                assert.equal(readSync(fd, frame, 5, n, offset), n);
                offset += n;
                queued += n;
                ws.onmessage({data: frame.buffer});
            }
        }
        const read = client.recv;
        client.recv = (stream, dst, peek) => {
            const n = read(stream, dst, peek);
            if (!peek && n > 0) {
                queued -= n;
                if (!queued && offset < size) timer = setTimeout(refill, 1);
            }
            return n;
        };
        ws.packet(2, id, ...headers);
        refill();
    };
}

const baseOptions = {
    skip: !process.env.PI || !process.env.BASE_ZFS || !process.env.BASE_MANIFEST,
    timeout: 2400000
};

function baseManifest() {
    const info = JSON.parse(readFileSync(process.env.BASE_MANIFEST, 'utf8'));
    const id = '2f1dc911-6401-4fa4-8e9d-67ea2e39c271';
    assert.equal(info.uuid, id);
    assert.equal(info.files[0].sha1, 'df1c4fc32c6fc13d1da10b392aafd5f6f934e71d');
    assert.equal(info.files[0].size, 248683168);
    return info;
}

async function verifyBase(run, output, info) {
    const id = info.uuid;
    assert.ok(output.includes('zones/' + id + '@final\n'), output);
    assert.ok(!output.includes(id + '-partial'), output);
    const cold = await run('imgadm list && imgadm get ' + id);
    assert.match(cold, new RegExp(id + '\\s+base-64-lts\\s+24\\.4\\.1\\s+smartos'));
    const saved = JSON.parse(cold.slice(cold.indexOf('{')));
    assert.equal(saved.manifest.files[0].sha1, info.files[0].sha1);
    const guid = await run('zfs get -Hp -o value guid zones/' + id + '@final');
    assert.equal(guid.trim(), '12569885133236075998');
    await run('zfs clone zones/' + id + '@final zones/check');
    assert.match(await run('cat /zones/check/root/etc/release'), /SmartOS x86_64/);
}

test('Rust imgadm imports a cached base image over Wisp and clones it offline', baseOptions, async t => {
    const info = baseManifest();
    const id = info.uuid;
    const fd = openSync(process.env.BASE_ZFS, 'r');
    t.after(() => closeSync(fd));
    const run = await machine(t, 512);
    const {client, requests} = await imageSource(t, info, sendBase(t, fd, info.files[0].size));
    await run('zpool create zones c0t0d0');
    const output = await run('imgadm import -S http://images.example.test:8080 ' + id +
        ' && zfs list -Hrt all -o name zones', client);
    assert.equal(requests.length, 2);
    await verifyBase(run, output, info);
});

// Write the cached files through the guest's own tmpfs. The PI handles
// verification, decompression, receive, promotion and manifest storage.
function stageBase(shell) {
    const enter = shell.enter;
    shell.enter = async (sys, ...args) => {
        const {vm} = shell;
        const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
        for (const [name, source] of [
            ['dataset.gz', process.env.BASE_ZFS], ['manifest', process.env.BASE_MANIFEST]
        ]) {
            const data = readFileSync(source);
            page.set(Buffer.from('/var/tmp/' + name + '\0'));
            const fd = sys.fileCall(5, 4096, 0x502, 0o600);
            assert.ok(fd >= 3);
            for (let offset = 0; offset < data.length; offset += page.length) {
                const chunk = data.subarray(offset, offset + page.length);
                page.set(chunk);
                assert.equal(sys.fileCall(4, fd, 4096, chunk.length), chunk.length);
            }
            assert.equal(sys.fileCall(6, fd), 0);
        }
        return enter(sys, ...args);
    };
}

test('Rust imgadm installs a staged base image offline', baseOptions, async t => {
    const info = baseManifest();
    const run = await machine(t, 512);
    await run('zpool create zones c0t0d0');
    const output = await run('imgadm install -m /var/tmp/manifest -f /var/tmp/dataset.gz && ' +
        'zfs list -Hrt all -o name zones', undefined, stageBase);
    await verifyBase(run, output, info);
});
