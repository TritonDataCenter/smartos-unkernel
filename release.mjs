import {rustTools} from './rust-image.mjs';

export const release = '20261207T202507Z';
export const url = 'https://us-central.manta.mnx.io/Joyent_Dev/public/SmartOS/' +
    release + '/platform-release-20261207-' + release + '.tgz';
const size = 220239863, start = 2394112, length = 368640000;

// SHA-256 of each successive 4 MiB of this exact gzip (last block is short).
// See tests/release.test.mjs for the original release digest and round trip.
const blockSize = 4 * 1024 * 1024;
const hashes = [
    '24e92273d4337259d56d954199f22001dd06578b648e78a26867d38d56b64aec',
    '465bed2ca47b5f1d0ab4485afcb7b43483413d51933db95a1c36cf484315a76f',
    '5cdb653ea03a7afc81a69d5456e8237f59dfdad53eaaf927b2994ff1b95a9b72',
    '494a9d8e6f7eff694f58de44f04cf305020bf85c4f5efc7cb90eee601a34b2ff',
    'b948c2a7d88d414c968119cee517b7066792f9b973e4d7592506301f2ab41a22',
    '1ef02e4dd940152f5e016ce865e7faba93b06997e8bd31e45f093920ed509eaf',
    'd2078773131be136826be3a0ad97e21dc9c83b51193a8516b6a4fec9d0d95e6c',
    '415cfa788353b335d037ac808f1e0b5b6d504aae170931826ed7b8c2090af509',
    '3afb7583f3d727a9246e5f1bf88b6b822f5ee915eb0f102fd371e82fbaa5d4aa',
    'd660a83c902d3c353f5385cd1f67a7dbea2a0a003b4d27e72c97cedb976b377a',
    'c22e0af5a0381b04b34401604196d46b2073e3e369b3b69bdfb0e8307c6165fe',
    '55b724b66e04bda054c03c739c4d85cd582b948a392f1c17ca87c0c0a64162c1',
    'aa6b9b707ae948c125ddaf09bf7ccd8ea7e59d51ad479facfee680b88c852084',
    'af6ba4d3c270eb927de201aa13091b21cab8b0ea2facdb24c3e456ccf2c06eb2',
    '7f7c4f972657c261225ec1912ec3e05824194f5f540ab76ef7b4d94f40139ec1',
    '6dd970ee88c923fe769f419df47a949aa4f5708d9e1c1683db49d20d4f7632f1',
    'fb74310a31004263569a19963d09287af916756fd155ee8c25d9c3c98c4e57f9',
    '1d818c1aa69e8524992f4b4caea01d194ae59f8a125ccd54f7e63f267f880302',
    'cde28d8b69140145b11d1074aff3481ccadbd2e45e18b439df8db490190a4896',
    'ec1f09b845093ab09b5a71071ff2e88415d8aca9b8223b7101ca58dfa6defaf2',
    '2db4abe09c2dc1b841c8cf5ee2077a01ae9be62d76f1b0b954f31edb288dea52',
    '58d7de571a0abff3590a94ee0a5354b4be5414b381f87358f98205fb4ae4a6ad',
    '14e811be811817ec45dca91f0a4c0fa7cae6e90d6306615a8a90e92f3c89e34c',
    'c952000a5b18a38fd121cea95fb71ba0fea79d6fc13bcd7de924ded48918aeb8',
    '2f30a9d1ee01a9f2d4f6ac1f8b87a96f03e29bb1561dbef91f5a42ccd42b6af6',
    '6bfd0d8b334b6126dec88ea9c5258a5f3ec78f68b38f9e0c5ea00ccfce45531f',
    '4b9990551323a90fcb762d5598182762cec88213f6d4d72b9bacab2bf9d823fc',
    '9bebc4f1fac754cdca24f6557562f011e5830a5fc13404c760964770acb4f315',
    '8b60da1cff2c7e05fd11949ca89ff173579be0cc80b1d53a5a2954245bd16420',
    '234b4b40908f53f181b0700c794acfdf828bfba52edb934cbf92e81328449375',
    '7ee1213229e88e15fa4ac9924fa5da3f086f611de433883db256b2ca83c1e281',
    '3a3d84de6203554c4f5efe45e903901e220b2dd3fc173c9678f6fe30aea1b845',
    '9ae79f77036222cab20928f9904de970d78f349959eb48dd93fd73e9e83bb132',
    '2e5b82773205eb63aa72f81e4b1b882bb86bf2078946116bbe4ba36724cd7efd',
    'c8fe9190ada2d90897041bdcbedce89412a3ae776d014a981f0bdf685d4b597f',
    '9ca24f270f47cee8087b9f6974e59f7fd76c3022109697c77a78b576f01a5ccb',
    'e41b694fcde135f78bb5c331a27ee7ecb7cd0071f6351c6a094e7b2e4652e2bd',
    '79d4ed3a46124cfc2808dbc6600e841c0f7305efdb316f870be8ff8cabcb8811',
    'ad0546e729cd57bec675a2c6408dcd05bc4c6d92023feffe3a310777be8b94a7',
    '8798dd6faa69199b5779831e9bc80842f3e2ca7b3719aa790a6ce56118afe8df',
    'ee5342a5e626715f3fc81becb219d660b57168087cbe4fc34ed172b388810fea',
    '2b85547f1fa82b6711cfed19572c4c5c13c7799116208e104db0b09d826cfea5',
    '05d3d302b37864d5042d5875dfe90430618f8bee700e3670a669870d76876d4c',
    'fcf67b726cb070099a7f1875946fe6b0897a1dace8dddb78e32c280af2319022',
    'fc5a1cd1da7cb0648787757751ee8aed52a9fa86e441681529f2a2e44de3aca1',
    'aab3a970655080196c7e6aad2b07523a1aec4200906b511b1861d89591e5e37c',
    'f399b4b7543cfb5425671abd48cddbe6357350afb4a8c4d0d7f54bffb5ccf643',
    '69dde7bbb7b116c01fd34912372bffcbd1d61d8adbe38a32e08ad6f3d22099bf',
    '43c1b25e108bf5871ed77a8e56b125e6838de4301872378c192ad4ec3cc6b981',
    '43e0d25e971ed212e091815f9e076e27b87ca47c454dfaf399429ec161d59d7a',
    'a797b391ae92d3c7be98ceb29c3777466ddc19fc2106bf03ae2bcaba6b4ad881',
    'dfefe2f0a533a23c212c81986cb69e08b169d3befb465839cacc32ecfecebc82',
    'eb4e7b20e5809532d9767edbd410d3a54e74f77eb42682ff5ef17d5418fffd81',
];

export const official = {release, url, size, start, length, hashes,
    archiveHash: '0b180d1146ca14edddac36564d0286d58cb536a8afea9fee921329e6e61ec70a'};

// Authenticate each block before it enters the decompressor. WebCrypto
// needs contiguous input. Hashing smaller blocks avoids a second copy of
// the entire compressed release and lets us unpack as we download.
function verify(report, {size, hashes}) {
    let position = 0, index = 0, used = 0;
    let block = new Uint8Array(blockSize);
    return new TransformStream({
        async transform(bytes, controller) {
            if (bytes.length > size - position) throw Error('Download too large');
            while (bytes.length) {
                const count = Math.min(bytes.length, block.length - used);
                block.set(bytes.subarray(0, count), used);
                bytes = bytes.subarray(count);
                used += count;
                position += count;
                if (used < block.length) continue;
                const digest = new Uint8Array(await crypto.subtle.digest('SHA-256', block));
                const hex = Array.from(digest, b => b.toString(16).padStart(2, '0')).join('');
                if (hex !== hashes[index++]) throw Error('SmartOS checksum mismatch');
                controller.enqueue(block);
                report('Downloading and verifying SmartOS · ' + Math.floor(position * 100 / size) + '%');
                block = new Uint8Array(Math.min(blockSize, size - position));
                used = 0;
            }
        },
        flush() {
            if (position !== size) throw Error('Incomplete download');
            report('Finishing the boot archive…');
        }
    });
}

// Keep only boot_archive, in Blob parts the worker can slice. Never
// materialize the full decompressed tar or extract paths to a filesystem.
async function bootArchive(stream, signal, {release, start, length}) {
    const name = 'platform-' + release + '/i86pc/amd64/boot_archive';
    const header = new Uint8Array(512);
    const parts = [];
    const page = new Uint8Array(1024 * 1024);
    let offset = 0, used = 0;
    await stream.pipeTo(new WritableStream({
        write(bytes) {
            const end = offset + bytes.length;
            if (end > start - 512 && offset < start) {
                const first = Math.max(start - 512, offset);
                header.set(bytes.subarray(first - offset, start - offset), first - (start - 512));
                if (end >= start && new TextDecoder().decode(header.subarray(0, name.length)) !== name)
                    throw Error('Unexpected SmartOS layout');
            }
            let pos = Math.max(0, start - offset);
            const limit = Math.min(bytes.length, start + length - offset);
            while (pos < limit) {
                const count = Math.min(page.length - used, limit - pos);
                page.set(bytes.subarray(pos, pos + count), used);
                pos += count;
                used += count;
                if (used === page.length) {
                    parts.push(new Blob([page]));
                    used = 0;
                }
            }
            offset = end;
        }
    }), {signal});
    signal.throwIfAborted();
    if (offset < start + length) throw Error('Unexpected SmartOS layout');
    if (used) parts.push(new Blob([page.subarray(0, used)]));
    return new File(parts, 'SmartOS ' + release);
}

export async function downloadRelease(signal, report, request = fetch, image = rustTools) {
    const {size, url} = image;
    const response = await request(url, {credentials:'omit', cache:'no-store', referrerPolicy:'no-referrer',
        redirect:'error', signal});
    if (!response.ok || !response.body) throw Error('Download failed (' + response.status + ')');
    const expected = response.headers.get('content-length');
    if (expected !== null && Number(expected) !== size) {
        await response.body.cancel();
        throw Error('Unexpected download size');
    }
    const tar = response.body.pipeThrough(verify(report, image)).pipeThrough(new DecompressionStream('gzip'));
    return bootArchive(tar, signal, image);
}
