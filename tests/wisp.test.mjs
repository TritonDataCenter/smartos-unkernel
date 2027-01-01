import assert from 'node:assert/strict';
import test from 'node:test';
import {relay} from './wisp-fixture.mjs';
import {validateWispUrl} from '../wisp.mjs';

async function connected(t) {
    const r = relay(t);
    r.ws.packet(3, 0, 1, 0, 0, 0);
    await r.ready;
    assert.equal(r.client.open(42, 'host', 443), 0);
    return r;
}

test('Wisp relay validation restricts plaintext to local development', () => {
    assert.equal(validateWispUrl('wss://Relay.Example:443'), 'wss://relay.example/');
    for (const url of ['ws://localhost', 'ws://127.0.0.1', 'ws://[::1]'])
        assert.equal(validateWispUrl(url), url + '/');
    for (const url of ['ws://relay.example', 'ws://localhost.test/', 'https://relay.example',
        'wss://user:pass@host', 'wss://host/?key=1', 'wss://host/#', '', null])
        assert.throws(() => validateWispUrl(url));
    globalThis.location = {protocol: 'https:'};
    try {
        assert.throws(() => validateWispUrl('ws://localhost'));
        globalThis.location.protocol = 'http:';
        assert.equal(validateWispUrl('ws://localhost'), 'ws://localhost/');
    } finally { delete globalThis.location; }
});

test('Wisp handshake requires CONTINUE on stream zero', async t => {
    const {ws, ready, status} = relay(t);
    ws.packet(3, 1, 1, 0, 0, 0);
    await assert.rejects(ready, /handshake/);
    assert.equal(ws.readyState, 3);
    assert.deepEqual(status, []);
});

test('Wisp TCP frames, credit, short writes, backpressure, peek and EOF', async t => {
    const {ws, client} = await connected(t);
    assert.deepEqual([...ws.frames[0]], [1, 1, 0, 0, 0, 1, 187, 1, 104, 111, 115, 116]);
    assert.equal(client.open(42, 'host', 443), -133);
    assert.equal(client.open(6, 'bad/host', 80), -22);
    assert.equal(client.events(42), 4);
    const bytes = Uint8Array.of(7, 8, 9);
    assert.equal(client.recv(42, bytes), -11);
    assert.equal(client.send(42, bytes), 3);
    assert.deepEqual([...ws.frames[1]], [2, 1, 0, 0, 0, 7, 8, 9]);
    assert.equal(client.events(42), 0);
    assert.equal(client.send(42, bytes), -11);
    const wait = client.wait(500);
    ws.packet(3, 1, 2, 0, 0, 0);
    assert.equal(await wait, true);
    ws.bufferedAmount = 1 << 20;
    assert.equal(client.send(42, bytes), -11);
    ws.bufferedAmount = 0;
    assert.equal(await client.wait(500), true);
    assert.equal(client.send(42, new Uint8Array(100000)), 65531);
    assert.equal(client.events(42), 4);
    ws.packet(2, 1, 1, 2);
    ws.packet(2, 1, 3, 4);
    assert.equal(client.events(42), 5);
    ws.packet(4, 1, 2);
    assert.equal(client.events(42), 17);
    for (const peek of [true, false]) {
        assert.equal(client.recv(42, bytes, peek), 3);
        assert.deepEqual([...bytes], [1, 2, 3]);
    }
    assert.equal(client.recv(42, bytes), 1);
    assert.equal(bytes[0], 4);
    assert.equal(client.recv(42, bytes), 0);
    assert.equal(client.send(42, bytes), -32);
    assert.equal(await client.wait(2), false);
});

test('closing and reusing a descriptor isolates late packets and reports SO_ERROR once', async t => {
    const {ws, client, status} = await connected(t);
    client.close(42);
    assert.deepEqual([...ws.frames.at(-1)], [4, 1, 0, 0, 0, 2]);
    assert.equal(client.open(42, 'other', 80), 0);
    ws.packet(4, 1, 0x48);
    assert.equal(client.events(42), 4);
    ws.packet(4, 2, 0x44);
    assert.equal(client.events(42), 25);
    assert.equal(client.error(42), 146);
    assert.equal(client.error(42), 0);
    assert.equal(client.open(1, 'host', 22), 0);
    const wait = client.wait(-1);
    ws.close();
    assert.equal(await wait, true);
    assert.equal(client.error(1), 131);
    assert.deepEqual(status, ['Wisp disconnected']);
    assert.equal(client.open(2, 'host', 80), -127);
});

test('Wisp bounds stream count, inbound bytes and frame sizes', async t => {
    const {client, ws} = await connected(t);
    for (let i = 0; i < 15; i++) assert.equal(client.open(i, 'host', 443), 0);
    assert.equal(client.open(16, 'host', 443), -132);
    const frame = new Uint8Array(65536 + 5);
    frame.set([2, 1]);
    for (let i = 0; i < 16; i++) ws.onmessage({data:frame.buffer});
    assert.equal(client.recv(42, new Uint8Array(1)), 1);
    ws.packet(2, 1, 99);
    const dst = new Uint8Array(1 << 20);
    assert.equal(client.recv(42, dst, true), dst.length);
    assert.equal(dst.at(-1), 99);
    ws.packet(2, 1, 100);
    assert.equal(client.error(42), 132);
    assert.equal(client.events(0), 4);
    ws.onmessage({data:new ArrayBuffer(frame.length + 1)});
    assert.equal(client.error(0), 131);
    assert.equal(ws.readyState, 3);
});

test('handshake timeout closes a silent peer', async t => {
    t.mock.timers.enable({apis: ['setTimeout']});
    const {ws, ready, client} = relay(t);
    t.mock.timers.tick(10000);
    await assert.rejects(ready, /timed out/);
    assert.equal(ws.readyState, 3);
    await assert.rejects(client.ready(), /closed/);
});

test('shutdown closes the socket once without a disconnect notification', async t => {
    const {client, ws, status} = await connected(t);
    const waits = [client.wait(-1), client.wait(1000)];
    client.shutdown();
    client.shutdown();
    assert.deepEqual(await Promise.all(waits), [true, true]);
    assert.deepEqual(status, []);
    assert.equal(ws.readyState, 3);
    assert.equal(client.send(42, Uint8Array.of(1)), -134);
    assert.equal(await client.wait(-1), false);
});

test('a Wisp burst survives wrapped growth, peek and release within the worker budget', async t => {
    const {client, ws} = await connected(t);
    const block = 65536;
    const frame = new Uint8Array(block + 5);
    function send(id, value) {
        frame.set([2, id]);
        frame.fill(value, 5);
        ws.onmessage({data:frame.buffer});
    }
    for (let i = 0; i < 4; i++) send(1, i);
    assert.equal(client.recv(42, new Uint8Array(block + 1)), block + 1);
    for (let i = 4; i <= 128; i++) send(1, i);
    const bytes = new Uint8Array(128 * block);
    assert.equal(client.recv(42, bytes, true), bytes.length - 1);
    for (let i = 1; i <= 128; i++) assert.equal(bytes[i * block - 2], i);
    assert.equal(client.open(9, 'second', 80), 0);
    for (let i = 0; i < 65; i++) send(2, 9);
    // Two 8 MiB buffers would leave no space for other streams.
    assert.equal(client.error(9), 132);
    assert.equal(client.recv(42, bytes), bytes.length - 1);
    assert.equal(bytes[0], 1);
    assert.equal(bytes.at(-2), 128);
    send(1, 77);
    assert.equal(client.recv(42, bytes), block);
    assert.equal(bytes[0], 77);
    client.close(9);
    for (let i = 0; i <= 128; i++) send(1, i);
    assert.equal(client.error(42), 132);
});
