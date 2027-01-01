import test from 'node:test';
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {readFileSync} from 'node:fs';
import {rangeReader, quickImage} from '../boot/quick.mjs';
import {ranges} from '../boot/ranges.mjs';

const sha = data => createHash('sha256').update(data).digest();

test('quick boot rejects missing ranges, changed data, and short responses', async () => {
    const attempt = (body, status) => quickImage(new AbortController().signal, () => {},
        async (url, options) => {
            assert.equal(url, ranges.url);
            assert.equal(options.headers.Range, 'bytes=0-' + (ranges.prefix-1));
            return new Response(body, {status, headers: {'Content-Length': String(ranges.prefix)}});
        });
    await assert.rejects(attempt('', 200), /requested range/);
    await assert.rejects(attempt('', 206), /verify/);
    await assert.rejects(attempt(new Uint8Array(ranges.prefix), 206), /verify/);
    const stop = new AbortController();
    stop.abort();
    await assert.rejects(quickImage(stop.signal, () => {}, () => {
        assert.fail('cancelled before the request');
    }), {name: 'AbortError'});
    const read = rangeReader(new Uint8Array(), sha, () => new Uint8Array(ranges.size));
    assert.throws(() => read(2 * 65536), /verify/);
    assert.throws(() => read(ranges.length), /outside/);
    assert.throws(() => read(-65536), /outside/);
});

test('all quick boot blocks map to the pinned public image', {skip: !process.env.SMARTOS_PACK}, async () => {
    const pack = readFileSync(process.env.SMARTOS_PACK);
    const image = await quickImage(new AbortController().signal, () => {}, async () =>
        new Response(pack.subarray(0, ranges.prefix), {status:206,
            headers:{'Content-Length': String(ranges.prefix)}}));
    let calls = 0;
    const read = rangeReader(image.warm, sha, (start, size) => {
        calls++;
        return pack.subarray(start, start + size);
    });
    for (const i of ranges.hot) read(i * 65536);
    assert.equal(calls, 0);
    const digest = createHash('sha256');
    for (let offset = 0; offset < image.size; offset += 65536) digest.update(read(offset));
    // Two full 1 MiB ranges already reside in the startup working set.
    assert.equal(calls, ranges.hashes.length - 2);
    assert.equal(digest.digest('hex'), '9f018bb948fcf6393eae747fc7cf4eb896b567be928953cc7b0e417f13d62f7d');
});
