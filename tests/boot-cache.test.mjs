import test from 'node:test';
import assert from 'node:assert/strict';
import {archiveDigest, readImage, removeImage, savedImages, saveImage} from '../desktop/boot-cache.mjs';

const signal = new AbortController().signal;
const image = {url:'https://example.org/release.tgz', release:'test', length:5};
const file = new Blob(['hello']);
image.archiveHash = await archiveDigest(file, signal);

function storage(t, denied = false) {
    const entries = new Map();
    const dir = {
        entries: () => entries.entries(),
        removeEntry: name => entries.delete(name),
        async getFileHandle(name, {create} = {}) {
            if (!entries.has(name) && !create) throw Error('unavailable');
            if (!entries.has(name)) {
                let bytes = new Blob();
                entries.set(name, {
                    getFile: () => bytes,
                    createWritable: () => {
                        const chunks = [];
                        return {
                            write(data) {
                                if (denied) throw Error('quota');
                                chunks.push(data);
                            },
                            close() { bytes = new Blob(chunks); },
                            async abort() {}
                        };
                    }
                });
            }
            return entries.get(name);
        }
    };
    Object.defineProperty(navigator, 'storage', {configurable:true, value:{
        getDirectory: () => ({getDirectoryHandle: () => dir})
    }});
    t.after(() => { delete navigator.storage; });
}

test('boot cache is optional when unavailable or out of space', async t => {
    assert.equal(await saveImage(image, file, signal), false);
    assert.equal((await savedImages([image])).size, 0);
    storage(t, true);
    assert.equal(await saveImage(image, file, signal), false);
});

test('only current releases are retained and a saved file survives cancellation', async t => {
    storage(t);
    const previous = {...image, archiveHash:'0'.repeat(64), url:'https://example.org/previous.tgz'};
    assert.equal(await saveImage(previous, file, signal), true);
    assert.equal(await saveImage(image, file, signal), true);
    assert.deepEqual(await savedImages([image]), new Set([image.url]));
    await assert.rejects(readImage(previous, signal), /unavailable/);
    const controller = new AbortController();
    await assert.rejects(readImage(image, controller.signal, () => controller.abort()), {name:'AbortError'});
    const restored = await readImage(image, signal);
    assert.equal(await restored.text(), 'hello');
    assert.equal(restored.name, 'SmartOS test');
    await removeImage(image);
    assert.equal((await savedImages([image])).size, 0);
});

test('reject and discard both short and same-size corrupt archives', async t => {
    storage(t);
    for (const content of ['x', 'jello']) {
        await saveImage(image, new Blob([content]), signal);
        await assert.rejects(readImage(image, signal), /verification/);
        await assert.rejects(readImage(image, signal), /unavailable/);
    }
});
