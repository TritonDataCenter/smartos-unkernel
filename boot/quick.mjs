import {ranges} from './ranges.mjs';

const chunk = 65536;
const mismatch = 'Could not verify the SmartOS image. Retry with a full download.';
const hex = bytes => Array.from(bytes, b => b.toString(16).padStart(2, '0')).join('');

export async function quickImage(signal, report, request = fetch) {
    signal.throwIfAborted();
    report('Loading 5.6 MiB for Quick start…');
    const {prefix, digest, url, hot} = ranges;
    const response = await request(url, {signal, credentials: 'omit', redirect: 'error',
        referrerPolicy: 'no-referrer', headers: {Range: 'bytes=0-' + (prefix - 1)}});
    if (response.status !== 206 || Number(response.headers.get('Content-Length')) !== prefix) {
        await response.body?.cancel();
        throw Error('Image server did not return the requested range');
    }
    const data = await response.arrayBuffer();
    if (data.byteLength !== prefix ||
        hex(new Uint8Array(await crypto.subtle.digest('SHA-256', data))) !== digest)
        throw Error(mismatch);
    signal.throwIfAborted();
    const stream = new Blob([data]).stream().pipeThrough(new DecompressionStream('gzip'));
    const warm = new Uint8Array(await new Response(stream).arrayBuffer());
    if (warm.length !== hot.length * chunk) throw Error(mismatch);
    signal.throwIfAborted();
    return {name: 'SmartOS · Quick start', size: ranges.length, warm};
}

// The guest UFS read callback must finish synchronously. Only the dedicated
// worker fetches on a miss. Never forward a guest path, URL or user input.
function readRange(start, size) {
    const xhr = new XMLHttpRequest();
    xhr.open('GET', ranges.url, false);
    xhr.responseType = 'arraybuffer';
    xhr.setRequestHeader('Range', 'bytes=' + start + '-' + (start + size - 1));
    try { xhr.send(); } catch {
        throw Error('Quick start lost its connection. Reconnect and restart.');
    }
    if (xhr.status !== 206) throw Error('Range unavailable. Retry with a full download.');
    return new Uint8Array(xhr.response);
}

export function rangeReader(warm, sha256, read = readRange) {
    const {hot, size, hashes, prefix, length} = ranges;
    const initial = new Map(hot.map((index, i) => [index * chunk, i * chunk]));
    // Bound the extra cache to eight 1 MiB ranges per worker.
    const recent = new Map();
    return offset => {
        if (!Number.isSafeInteger(offset) || offset % chunk || offset < 0 || offset >= length)
            throw Error('Read outside the SmartOS image');
        const at = initial.get(offset);
        if (at !== undefined) return warm.subarray(at, at + chunk);
        const index = Math.floor(offset / size);
        const start = index * size;
        let bytes = recent.get(index);
        if (!bytes) {
            const count = Math.min(length - start, size);
            bytes = read(prefix + start, count);
            if (bytes.length !== count || hex(sha256(bytes)) !== hashes[index]) throw Error(mismatch);
            if (recent.size === 8) recent.delete(recent.keys().next().value);
            recent.set(index, bytes);
        }
        return bytes.subarray(offset - start, offset - start + chunk);
    };
}
