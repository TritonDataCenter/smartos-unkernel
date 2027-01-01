// Back up detached 4 GiB disks. Validate the whole sparse index before
// touching OPFS. Restore only into a fresh, randomly named recovery disk.
import {OpfsDisk} from '../unkernel/core/opfs-disk.mjs';
import {opfsDiskDir} from '../unkernel/web/opfs.mjs';
import {archiveDigest} from '../desktop/boot-cache.mjs';
import {openStorage, diskSize, diskIdentity, recoveryName} from './storage.mjs';

const block = 4096;
const signal = new AbortController().signal;
const tag = zfs => zfs ? 'SMARTZ01' : 'SMARTR01';
const text = bytes => new TextDecoder().decode(bytes);
const progress = message => postMessage({progress:message.replace('saved image', 'backup')});

async function backup(zfs, recovery) {
    const disk = await openStorage(undefined, zfs, recovery, false);
    try {
        const {parts} = await disk.exportParts();
        const data = new Blob([tag(zfs), ...parts]);
        const checksum = await archiveDigest(data, signal, progress);
        return new Blob([data, checksum], {type:'application/octet-stream'});
    } finally {
        disk.close();
    }
}

async function unpack(file) {
    const header = new DataView(await file.slice(0, 32).arrayBuffer());
    const kind = text(header.buffer.slice(0, 8));
    if (header.byteLength !== 32 || (kind !== tag(false) && kind !== tag(true)) ||
        text(header.buffer.slice(8, 16)) !== 'KWSPARS1' ||
        header.getBigUint64(16, true) !== BigInt(diskSize) || header.getUint32(24, true) !== block)
        throw Error('Choose a SmartOS disk backup.');
    const count = header.getUint32(28, true);
    const start = 32 + count * 8;
    if (count > diskSize / block || file.size !== start + count * block + 64)
        throw Error('Incomplete disk backup.');
    const digest = text(await file.slice(-64).arrayBuffer());
    if (await archiveDigest(file.slice(0, -64), signal, progress) !== digest)
        throw Error('Backup checksum mismatch.');
    const index = new DataView(await file.slice(32, start).arrayBuffer());
    let last = -1;
    for (let i = 0; i < count; i++) {
        const n = Number(index.getBigUint64(i * 8, true));
        if (n <= last || n >= diskSize / block) throw Error('Invalid backup block index.');
        last = n;
    }
    return {zfs:kind === tag(true), start, count, index};
}

async function restore(file) {
    const {zfs, start, count, index} = await unpack(file);
    const name = 'smartos-copy-' + (zfs ? 'zfs-' : 'raw-') + crypto.randomUUID();
    const dir = await opfsDiskDir(name);
    if ((await dir.list()).length) throw Error('Recovery disk already exists.');
    const disk = await OpfsDisk.open(dir, {name});
    try {
        if (disk.header || (await dir.list()).some(n => n !== 'meta'))
            throw Error('Recovery disk is not empty.');
        await disk.beginFormat({identity:diskIdentity(name), size:diskSize, origin:'imported'});
        for (let i = 0; i < count; i += 256) {
            const length = Math.min(256, count - i);
            const offset = start + i * block;
            const bytes = new Uint8Array(await file.slice(offset, offset + length * block).arrayBuffer());
            if (bytes.length !== length * block) throw Error('Incomplete backup read.');
            await disk.putBlocks(Array.from({length}, (_, j) =>
                [Number(index.getBigUint64((i + j) * 8, true)), bytes.subarray(j * block, (j + 1) * block)]));
            postMessage({progress:'Importing · ' + Math.floor(100 * (i + length) / count) + '%'});
        }
        await disk.completeFormat();
    } finally {
        disk.close();
    }
    return name;
}

self.onmessage = async ({data:{file, zfs, recovery}}) => {
    try {
        if (recovery && !recoveryName(recovery)) throw Error('Invalid recovery disk.');
        if (file) postMessage({name:await restore(file)});
        else postMessage({blob:await backup(zfs, recovery)});
    } catch (error) {
        const reason = error.name === 'QuotaExceededError' ? 'Insufficient browser storage.' :
            error.name === 'DiskInUseError' ? 'Disk in use. Detach it and reboot before exporting.' : error.message;
        postMessage({error:reason});
    }
};
