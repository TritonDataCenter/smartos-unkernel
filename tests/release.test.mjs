import test from 'node:test';
import assert from 'node:assert/strict';
import {downloadRelease, url} from '../release.mjs';

test('public SmartOS download uses a pinned HTTPS release and rejects unexpected responses', async () => {
    const {signal} = new AbortController();
    const get = response => downloadRelease(signal, () => {}, (path, options) => {
        assert.equal(path, url);
        assert.match(path, /^https:\/\/us-central\.manta\.mnx\.io\/.*20261207T202507Z\.tgz$/);
        assert.deepEqual(options, {credentials:'omit', referrerPolicy:'no-referrer',
            redirect:'error', signal});
        return response;
    });
    await assert.rejects(get(new Response(null, {status: 404})), /404/);
    await assert.rejects(get(new Response('x', {headers:{'content-length':'1'}})), /size/);
    await assert.rejects(get(new Response('short')), /Incomplete/);
});
