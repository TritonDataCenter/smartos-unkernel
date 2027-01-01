// Read just the files needed by the bootstrap test from a local PI Blob.
// Layout from illumos sys/fs/ufs_{fs,inode,fsdir}.h. No mount or extraction.
const view = bytes => new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);

export async function openArchive(blob) {
    async function read(offset, size) {
        if (offset < 0 || offset + size > blob.size)
            throw Error('Read outside boot archive');
        return new Uint8Array(await blob.slice(offset, offset + size).arrayBuffer());
    }

    const sb = view(await read(8192, 2048));
    const field = i => sb.getUint32(i * 4, true);
    const block = field(12), frag = field(13), ipg = field(46), fpg = field(47);
    if (sb.getUint32(1372, true) !== 0x11954 || !ipg || !fpg ||
        ![4096, 8192].includes(block) || ![512, 1024, 2048, 4096].includes(frag))
        throw Error('Expected an unpacked little-endian UFS1 boot_archive');

    async function inode(number, type) {
        const group = Math.floor(number / ipg);
        const start = group * fpg + field(6) * (group & ~field(7)) + field(4);
        const info = view(await read(start * frag + number % ipg * 128, 128));
        if ((info.getUint16(0, true) & 0xf000) !== type)
            throw Error('Unexpected inode type (symlinks unsupported)');
        const size = Number(info.getBigUint64(8, true));
        // Limit whole-file probes even when a corrupt inode claims a huge size.
        const fanout = block / 4;
        if (size > Math.min(blob.size, 32 * 1024 * 1024))
            throw Error('Archive entry too large for bootstrap probe');
        const bytes = new Uint8Array(size);
        const pointer = i => info.getUint32(40 + i * 4, true);
        const table = async addr => addr ? view(await read(addr * frag, block)) : null;
        let indirect, outer;
        for (let offset = 0; offset < size; offset += block) {
            const i = offset / block;
            const index = (i - 12) % fanout;
            if (i === 12) indirect = await table(pointer(12));
            if (i === 12 + fanout) outer = await table(pointer(13));
            if (i >= 12 + fanout && index === 0) {
                const group = (i - 12 - fanout) / fanout;
                indirect = await table(outer?.getUint32(group * 4, true));
            }
            const addr = i < 12 ? pointer(i) : indirect?.getUint32(index * 4, true);
            if (addr)
                bytes.set(await read(addr * frag, Math.min(block, size - offset)), offset);
        }
        return bytes;
    }

    async function lookup(parent, name) {
        const bytes = await inode(parent, 0x4000);
        const dir = view(bytes);
        for (let i = 0; i < bytes.length;) {
            const id = dir.getUint32(i, true);
            const len = dir.getUint16(i + 4, true);
            const n = dir.getUint16(i + 6, true);
            if (len < 8 + n || i + len > bytes.length)
                throw Error('Invalid directory record');
            if (id && new TextDecoder().decode(bytes.subarray(i + 8, i + 8 + n)) === name)
                return id;
            i += len;
        }
        throw Error('Missing archive entry ' + name);
    }

    return async path => {
        let id = 2;
        for (const name of path.split('/').filter(Boolean))
            id = await lookup(id, name);
        return inode(id, 0x8000);
    };
}
