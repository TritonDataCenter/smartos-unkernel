import {DiskInUseError, OPFS_EXTENT, OpfsDisk} from '../unkernel/core/opfs-disk.mjs';
import {opfsDiskDir} from '../unkernel/web/opfs.mjs';

export const diskSize = 4 * 1024 ** 3;
export const diskIdentity = name => name + ' size=' + diskSize + ' bs=4096';
export const recoveryName = name => /^smartos-copy-(zfs|raw)-[a-f0-9-]{36}$/.test(name);

const unrecognized = () => Error('Incomplete or unrecognized SmartOS disk. Existing files were preserved.');

// OpfsDisk tolerates unrelated entries and treats missing extents as
// holes. Before offering this disk for creation or backup, check that
// those holes cannot mask an unfamiliar layout or a lost first write.
async function checkLayout(disk, identity, entries, dir) {
    const h = disk.header;
    const files = entries.filter(n => n !== 'meta');
    if (!h || h.complete !== true || h.identity !== identity || h.size !== diskSize ||
        h.extent !== OPFS_EXTENT || h.gen < 0 || !entries.includes('meta') ||
        files.length !== disk.extents || files.length > diskSize / OPFS_EXTENT)
        throw unrecognized();

    // The generation is flushed before the very first extent write.
    if (!files.length && h.gen !== 0) throw unrecognized();
    await Promise.all(files.map(async file => {
        const index = Number(file.slice(1));
        if (!Number.isInteger(index) || file !== 'e' + index ||
            index < 0 || index >= diskSize / OPFS_EXTENT)
            throw unrecognized();
        const size = await dir.size(file);
        if (!size || size > OPFS_EXTENT) throw unrecognized();
    }));
}

// OpfsDisk holds its exclusive metadata handle until the worker exits.
// Format only a new directory. Never erase a damaged or unfamiliar disk.
async function attach(name, onError, initialize) {
    const size = diskSize, identity = diskIdentity(name);
    const dir = await opfsDiskDir(name);
    const before = await dir.list();
    const fresh = !before.length;
    // open() creates meta, so refuse orphaned files before taking the lock.
    if (!fresh && !before.includes('meta')) throw unrecognized();
    if (fresh && !initialize) throw Error('No disk found. Attach one before exporting.');
    const disk = await OpfsDisk.open(dir, {name, onError, waitMs: 1500});
    try {
        const entries = await dir.list();
        if (fresh && !disk.header && entries.length === 1 && entries[0] === 'meta')
            await disk.format({identity, size});
        await checkLayout(disk, identity, entries, dir);
        return disk;
    } catch (err) {
        disk.close();
        throw err;
    }
}

// WebKit may return a generic InvalidStateError on a second sync handle.
// Claim the tab lock first for a consistent busy signal. The metadata
// handle still enforces exclusivity if Web Locks are unavailable.
export async function openStorage(onError, zvol = false, recovery, initialize = true) {
    if (recovery && !recoveryName(recovery)) throw Error('Invalid recovery name');
    const name = recovery || (zvol ? 'smartos-zvol-v1' : 'smartos-data-v1');
    if (!navigator.locks) return attach(name, onError, initialize && !recovery);
    const ready = Promise.withResolvers();
    navigator.locks.request('kwdisk:' + name, {ifAvailable:true}, async lock => {
        if (!lock) throw new DiskInUseError('Data disk already in use');
        const disk = await attach(name, onError, initialize && !recovery);
        ready.resolve(disk);
        // This dedicated worker has exactly one session. Terminating it
        // releases this lock along with any outstanding sync file handles.
        return new Promise(() => {});
    }).catch(ready.reject);
    return ready.promise;
}
