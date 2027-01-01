import {DiskInUseError, OpfsDisk} from '../unkernel/core/opfs-disk.mjs';
import {opfsDiskDir} from '../unkernel/web/opfs.mjs';

const size = 4 * 1024 ** 3;

// OpfsDisk holds its exclusive metadata handle until the worker exits.
// Format only a new directory. Never erase a damaged or unfamiliar disk.
async function attach(name, onError) {
    const identity = name + ' size=' + size + ' bs=4096';
    const dir = await opfsDiskDir(name);
    const fresh = !(await dir.list()).length;
    const disk = await OpfsDisk.open(dir, {name, onError, waitMs: 1500});
    try {
        if (fresh && !disk.header && (await dir.list()).every(n => n === 'meta'))
            await disk.format({identity, size});
        if (disk.identity !== identity || disk.size !== size)
            throw Error('Incomplete or unrecognized SmartOS disk. Existing files were preserved.');
        return disk;
    } catch (err) {
        disk.close();
        throw err;
    }
}

// WebKit may return a generic InvalidStateError on a second sync handle.
// Claim the tab lock first for a consistent busy signal. The metadata
// handle still enforces exclusivity if Web Locks are unavailable.
export async function openStorage(onError, zvol = false) {
    const name = zvol ? 'smartos-zvol-v1' : 'smartos-data-v1';
    if (!navigator.locks) return attach(name, onError);
    const ready = Promise.withResolvers();
    navigator.locks.request('kwdisk:' + name, {ifAvailable:true}, async lock => {
        if (!lock) throw new DiskInUseError('Data disk already in use');
        const disk = await attach(name, onError);
        ready.resolve(disk);
        // This dedicated worker has exactly one session. Terminating it
        // releases this lock along with any outstanding sync file handles.
        return new Promise(() => {});
    }).catch(ready.reject);
    return ready.promise;
}
