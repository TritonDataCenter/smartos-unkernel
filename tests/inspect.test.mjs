import test from 'node:test';
import assert from 'node:assert/strict';
import {inspectPool} from '../boot/inspect.mjs';

function session() {
    let count = 0n, requests = 0;
    const owner = {create: () => ({count: () => count}), disk: {size: 2 ** 32}};
    const pool = inspectPool(owner, async reader => {
        const buffer = new Uint8Array(4);
        while (await reader.exchange(() => buffer) === 0) {
            requests++;
            buffer[0]++;
        }
        return {result: {exitCode: 0}};
    }, true);
    return {pool, instructions: n => { count = n; }, requests: () => requests};
}

test('mark an active import for export only between completed storage requests', async () => {
    const {pool, requests} = session();
    const buf = new Uint8Array(4);
    for (let i = 0; i < 256; i++) {
        assert.equal(pool.needsExport(), false);
        assert.equal(await pool.query(() => buf), 0);
        assert.equal(buf[0], (i + 1) & 255);
    }
    assert.equal(pool.needsExport(), true);
    await pool.close();
    assert.equal(requests(), 256);
});

test('a busy import reserves enough instructions to export', async () => {
    const {pool, instructions, requests} = session();
    instructions(1_000_000_000n);
    assert.equal(await pool.query(() => new Uint8Array(4)), 0);
    assert.equal(pool.needsExport(), true);
    await pool.close();
    assert.equal(requests(), 1);
});

test('a receive stays on its writer until the last chunk or cancellation', async () => {
    const owner = {create: () => ({count: () => 1_000_000_000n}), disk: {size: 2 ** 32}};
    let closed = false, writer;
    const pool = inspectPool(owner, async reader => {
        writer = reader;
        const buffer = new Uint8Array(24);
        while (await reader.exchange(() => buffer) === 0) {
            // Leave interleaved queries untouched as in the native reply.
            if (buffer[0] === 51) buffer[0] = 52; // ZQ_MORE
        }
        // A cancelled stream must be able to report the abort and exit.
        assert.equal(await reader.exchange(() => buffer), -5);
        closed = true;
        return {result: {exitCode: 0}};
    }, true);
    const request = new Uint8Array(24);
    request.set([51, 0, 0, 128]); // ZQ_RECEIVE | ZQ_RW
    assert.equal(await pool.query(() => request), 0);
    assert.equal(pool.needsExport(() => request), false);
    assert.equal(await pool.query(() => request), 0);
    assert.equal(writer.receiveBytes, undefined); // no data yet
    new DataView(request.buffer).setBigUint64(16, 65536n, true);
    assert.equal(await pool.query(() => request), 0);
    assert.equal(writer.receiveBytes, 65536);
    assert.equal(owner.receiveBytes, 65536);
    // A zfs list subprocess can check free space between pipe refills,
    // even when the inspector would normally export a busy writer.
    const stats = request.slice();
    for (const op of [1, 2, 3, 4, 5, 6, 8, 9, 10, 14, 15]) {
        stats[0] = op;
        assert.equal(pool.needsExport(() => stats), false);
        assert.equal(await pool.query(() => stats), 0);
        assert.equal(stats[0], op);
    }
    for (const op of [7, 11, 12, 13, 30, 51, 53, 60]) {
        stats[0] = op;
        assert.equal(pool.needsExport(() => stats), true);
        assert.equal(await pool.query(() => stats), -5);
    }
    assert.equal(writer.receiveBytes, 65536);
    assert.equal(owner.receiveBytes, 65536);
    request[4] = 5; // I/O failure
    assert.equal(await pool.query(() => request), 0);
    assert.equal(writer.receiveBytes, 65536);
    assert.equal(pool.needsExport(() => new Uint8Array(8)), true);
    await pool.close();
    assert.equal(closed, true);
});
