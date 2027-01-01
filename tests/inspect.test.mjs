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
