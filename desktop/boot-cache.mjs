// Cache only the extracted public boot archives. A cache entry is never
// trusted just because the browser stored it under the expected URL.
const name = 'try-smartos-boot-v1';
const block = 4 * 1024 * 1024;

// SHA-256 over the ordered binary SHA-256 digests of 4 MiB UFS blocks.
// Bound the temporary buffers even on browsers with small JS heaps.
export async function archiveDigest(file, signal, report = () => {}, parts) {
    const count = Math.ceil(file.size / block);
    const hashes = new Uint8Array(32 * count);
    const workers = [];
    let next = 0, done = 0, stopped = false;
    async function check(parallel) {
        let worker;
        while (!stopped && next < count) {
            signal.throwIfAborted();
            const i = next++;
            const buffer = await file.slice(i * block, (i + 1) * block).arrayBuffer();
            signal.throwIfAborted();
            if (stopped) return;
            if (parts) parts[i] = new Blob([buffer]);
            let hash;
            if (parallel && !worker) {
                try {
                    worker = new Worker(new URL('./image-hash.mjs', import.meta.url), {type:'module'});
                    workers.push(worker);
                } catch {
                    parallel = false;
                }
            }
            if (worker) {
                hash = await new Promise(resolve => {
                    worker.onmessage = event => resolve(event.data);
                    worker.onerror = worker.onmessageerror = () => resolve(null);
                    worker.postMessage(buffer);
                });
                if (!hash) {
                    parallel = false;
                    worker = null;
                }
            }
            hash ??= await crypto.subtle.digest('SHA-256', buffer);
            hashes.set(new Uint8Array(hash), 32 * i);
            report('Checking saved image · ' + Math.floor(100 * ++done / count) + '%');
        }
    }
    const lanes = Math.min(3, count, globalThis.navigator?.hardwareConcurrency || 1);
    try {
        await Promise.all(Array.from({length:lanes}, (_, i) =>
            check(i > 0 && typeof Worker !== 'undefined')));
    } finally {
        stopped = true;
        for (const worker of workers) worker.terminate();
    }
    const digest = await crypto.subtle.digest('SHA-256', hashes);
    signal.throwIfAborted();
    return Array.from(new Uint8Array(digest), b => b.toString(16).padStart(2, '0')).join('');
}

async function directory() {
    const root = await navigator.storage.getDirectory();
    return root.getDirectoryHandle(name, {create:true});
}

const filename = image => image.archiveHash + '.ufs';

export async function savedImages(releases) {
    try {
        const dir = await directory();
        const found = new Set();
        for await (const [key, handle] of dir.entries()) {
            const image = releases.find(item => filename(item) === key);
            if (!image) {
                if (/^[0-9a-f]{64}\.ufs$/.test(key)) await dir.removeEntry(key);
            } else if ((await handle.getFile()).size === image.length) {
                found.add(image.url);
            }
        }
        return found;
    } catch {
        return new Set();
    }
}

export async function saveImage(image, file, signal) {
    let writer;
    try {
        const dir = await directory();
        const handle = await dir.getFileHandle(filename(image), {create:true});
        writer = await handle.createWritable();
        for (let pos = 0; pos < file.size; pos += block) {
            signal.throwIfAborted();
            await writer.write(await file.slice(pos, pos + block).arrayBuffer());
        }
        signal.throwIfAborted();
        await writer.close();
        return true;
    } catch {
        // Low quota, private browsing or eviction must never block a boot.
        if (writer) await writer.abort().catch(() => {});
        signal.throwIfAborted();
        return false;
    }
}

export async function removeImage(image) {
    await (await directory()).removeEntry(filename(image));
}

export async function readImage(image, signal, report) {
    const dir = await directory();
    const handle = await dir.getFileHandle(filename(image));
    const file = await handle.getFile();
    signal.throwIfAborted();
    // Keep the verified bytes independent of later eviction or removal.
    const parts = [];
    if (file.size !== image.length ||
        await archiveDigest(file, signal, report, parts) !== image.archiveHash) {
        await dir.removeEntry(filename(image));
        throw Error('Saved image failed verification');
    }
    return new File(parts, 'SmartOS ' + image.release);
}
