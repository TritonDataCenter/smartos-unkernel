// The member position applies ONLY to this exact gzip, verified before
// decompression. Never extract a path from an arbitrary tar onto a disk.
export const release = '20261207T202507Z';
export const url = 'https://us-central.manta.mnx.io/Joyent_Dev/public/SmartOS/' +
    release + '/platform-release-20261207-' + release + '.tgz';
const sha256 = '8308a72c2730c7dd90201e756c271d68c3d4ff1b6d11098871f2151a97d82e80';
const size = 220239863, start = 2394112, length = 368640000;

async function verifiedDownload(signal, report, request) {
    const response = await request(url, {credentials:'omit', referrerPolicy:'no-referrer',
        redirect:'error', signal});
    if (!response.ok || !response.body) throw Error('Download failed (' + response.status + ')');
    const expected = response.headers.get('content-length');
    if (expected !== null && Number(expected) !== size) {
        await response.body.cancel();
        throw Error('Unexpected download size');
    }
    const buffer = new Uint8Array(size);
    let position = 0, percent = -1;
    // Some WebKit versions expose a reader without an async iterator.
    const reader = response.body.getReader();
    try {
        for (;;) {
            const {done, value: bytes} = await reader.read();
            if (done) break;
            if (bytes.length > size - position) {
                await reader.cancel();
                throw Error('Download too large');
            }
            buffer.set(bytes, position);
            position += bytes.length;
            const progress = Math.floor(position * 100 / size);
            if (progress !== percent) report('Downloading SmartOS · ' + progress + '%');
            percent = progress;
        }
    } finally {
        reader.releaseLock();
    }
    if (position !== size) throw Error('Incomplete download');
    report('Checking SHA-256…');
    const digest = new Uint8Array(await crypto.subtle.digest('SHA-256', buffer));
    if (Array.from(digest, byte => byte.toString(16).padStart(2, '0')).join('') !== sha256)
        throw Error('SmartOS checksum mismatch');
    return new Blob([buffer]);
}

export async function downloadRelease(signal, report, request = fetch) {
    const gzip = await verifiedDownload(signal, report, request);
    signal.throwIfAborted();
    report('Unpacking the boot archive…');
    const stream = gzip.stream().pipeThrough(new DecompressionStream('gzip'), {signal});
    const tar = await new Response(stream).blob();
    signal.throwIfAborted();
    const name = 'platform-' + release + '/i86pc/amd64/boot_archive';
    const header = tar.slice(start - 512, start);
    if (tar.size < start + length || await header.slice(0, name.length).text() !== name)
        throw Error('Unexpected SmartOS layout');
    return new File([tar.slice(start, start + length)], 'SmartOS ' + release);
}
