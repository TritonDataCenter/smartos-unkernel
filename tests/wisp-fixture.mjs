import assert from 'node:assert/strict';
import {wisp} from '../wisp.mjs';

// No real endpoints. A distinct WebSocket double for each test.
export function relay(t) {
    const original = globalThis.WebSocket;
    let ws;
    globalThis.WebSocket = class {
        readyState = 1;
        bufferedAmount = 0;
        frames = [];
        constructor(url) { this.url = url; ws = this; }
        send(bytes) { this.frames.push(bytes); }
        close() { this.readyState = 3; this.onclose?.(); }
        packet(type, id, ...body) {
            const data = Uint8Array.of(type, id, 0, 0, 0, ...body).buffer;
            this.onmessage({data});
        }
    };
    const status = [];
    const client = wisp('wss://relay.example', text => status.push(text));
    t.after(() => { client.shutdown(); globalThis.WebSocket = original; });
    assert.equal(ws, undefined);
    assert.equal(client.open(1, 'host', 80), -127);
    const ready = client.ready();
    assert.equal(ws.url, 'wss://relay.example/');
    assert.equal(ws.binaryType, 'arraybuffer');
    return {ws, client, ready, status};
}
