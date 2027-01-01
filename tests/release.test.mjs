import test from 'node:test';
import {createHash} from 'node:crypto';
import {createReadStream} from 'node:fs';
import assert from 'node:assert/strict';
import {archiveDigest} from '../desktop/boot-cache.mjs';
import {rustTools} from '../rust-image.mjs';
import {downloadRelease, official} from '../release.mjs';

test('public SmartOS download uses a pinned HTTPS release and rejects unexpected responses', async () => {
    const {signal} = new AbortController();
    const get = response => downloadRelease(signal, () => {}, (path, options) => {
        assert.equal(path, rustTools.url);
        assert.match(path, /^https:\/\/us-central\.manta\.mnx\.io\/.*rust-tools-20270101-r2-9f018bb948fc\.tgz$/);
        assert.deepEqual(options, {credentials:'omit', cache:'no-store', referrerPolicy:'no-referrer',
            redirect:'error', signal});
        return response;
    });
    await assert.rejects(get(new Response(null, {status: 404})), /404/);
    await assert.rejects(get(new Response('x', {headers:{'content-length':'1'}})), /size/);
    const short = new Response('short');
    // Safari 26 has getReader() but no async iterator on response bodies.
    Object.defineProperty(short.body, Symbol.asyncIterator, {value: undefined});
    await assert.rejects(get(short), /Incomplete/);
    assert.equal(short.body.locked, false);
});

test('reject a corrupt block before unpacking it or waiting for EOF', async () => {
    const source = new ReadableStream({
        start(controller) {
            controller.enqueue(new Uint8Array(4095));
            controller.enqueue(new Uint8Array(4 * 1024 * 1024));
        }
    });
    const {signal} = new AbortController();
    await assert.rejects(downloadRelease(signal, assert.fail, () => new Response(source)), /checksum/);
});

test('cancelling a stalled download propagates to the response stream', async () => {
    const abort = new AbortController();
    const cancelled = Promise.withResolvers();
    const source = new ReadableStream({
        pull() { abort.abort(); },
        cancel: cancelled.resolve
    });
    await assert.rejects(downloadRelease(abort.signal, assert.fail, () => new Response(source)),
        {name: 'AbortError'});
    await cancelled.promise;
});

const testImage = process.env.SMARTOS_RUST_TGZ;
test('the default download yields the locked Rust test archive', {skip: !testImage}, async () => {
    const {signal} = new AbortController();
    const image = await downloadRelease(signal, () => {}, () =>
        new Response(createReadStream(testImage, {highWaterMark: 131071})));
    assert.equal(image.size, 389120000);
    assert.equal(await archiveDigest(image, signal), rustTools.archiveHash);
    const hash = createHash('sha256');
    for await (const bytes of image.stream()) hash.update(bytes);
    assert.equal(hash.digest('hex'), '9f018bb948fcf6393eae747fc7cf4eb896b567be928953cc7b0e417f13d62f7d');
});

const archive = process.env.SMARTOS_TGZ;
test('extract the exact UFS image across uneven network chunks', {skip: !archive}, async () => {
    const gzip = createHash('sha256'), ufs = createHash('sha256');
    const source = createReadStream(archive, {highWaterMark: 131071});
    const {signal} = new AbortController();
    let blocks = 0;
    const image = await downloadRelease(signal, message => {
        if (message.startsWith('Downloading')) blocks++;
    }, () => new Response((async function* () {
        for await (const bytes of source) {
            gzip.update(bytes);
            yield bytes;
        }
    })()), official);
    assert.equal(blocks, 53);
    assert.equal(gzip.digest('hex'), '8308a72c2730c7dd90201e756c271d68c3d4ff1b6d11098871f2151a97d82e80');
    assert.equal(image.size, 368640000);
    assert.equal(await archiveDigest(image, signal), official.archiveHash);
    for await (const bytes of image.stream()) ufs.update(bytes);
    assert.equal(ufs.digest('hex'), '3292fc25b91a38ed27bac0ed00c16268ee897413f5c73fd64c33127c9aef20dc');
});
