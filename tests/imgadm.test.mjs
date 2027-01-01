import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, ftruncateSync, mkdtempSync, openSync, readFileSync, readSync, rmSync, writeSync} from 'node:fs';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {guest} from '../exec.mjs';
import {start} from '../boot/start.mjs';
import {relay} from './wisp-fixture.mjs';

const uuid = '3ddca7c5-69f6-4de7-9a5d-b280954bfa19';
const dataset = 'zones/' + uuid;
const options = {skip: !process.env.PI || !process.env.ZPL || !process.env.RUST_IMGADM, timeout: 180000};

// Real Wisp framing on a local WebSocket double. Only the two fixture
// requests are allowed. Keep compressed data binary across the HTTP reply.
async function imageSource(t, file, sha1) {
    const data = Buffer.from(readFileSync(new URL(file, import.meta.url), 'utf8'), 'base64');
    const manifest = Buffer.from(JSON.stringify({
        v: 2, uuid, owner: '00000000-0000-0000-0000-000000000000',
        name: 'fixture', version: '1.0.0', state: 'active', os: 'smartos',
        type: 'zone-dataset', public: true, disabled: false,
        files: [{compression: 'gzip', size: data.length, sha1}]
    }));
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
        const path = 'GET /images/' + uuid + (file ? '/file' : '') + ' HTTP/1.1';
        assert.equal(request.split('\r\n')[0], path);
        requests.push(path);
        const type = file ? 'application/octet-stream' : 'application/json';
        const body = file ? data : manifest;
        const headers = Buffer.from('HTTP/1.1 200 OK\r\nContent-Type: ' + type +
            '\r\nConnection: close\r\nContent-Length: ' + body.length + '\r\n\r\n');
        setTimeout(() => ws.packet(2, id, ...headers, ...body), 10);
    };
    return {client, requests};
}

function machine(t) {
    const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
    const cpu = wasm('cpu'), boot = wasm('boot');
    const dir = mkdtempSync(join(tmpdir(), 'smartos-imgadm-'));
    t.after(() => rmSync(dir, {recursive: true}));
    const image = openSync(process.env.PI, 'r');
    t.after(() => closeSync(image));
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
    return async (command, network) => {
        const shell = guest(cpu, undefined, ['/sbin/sh', '-c', command]);
        shell.zvol = shell.mountUsr = shell.multi = true;
        shell.disk = disk;
        shell.network = network;
        const {result} = await start(boot, 128,
            (off, dst) => readSync(image, dst, 0, dst.length, off), {guest: shell});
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
        const run = machine(t);
        const {client, requests} = await imageSource(t, file, sha1);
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
        const info = JSON.parse(cold.slice(cold.indexOf('{')));
        assert.equal(info.zpool, 'zones');
        assert.equal(info.manifest.uuid, uuid);
        assert.equal(info.manifest.files[0].sha1, sha1);
    });
}
