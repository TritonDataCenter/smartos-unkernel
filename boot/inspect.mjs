import {guest} from '../exec.mjs';

// Only one ioctl can be in flight on the worker. An isolated guest keeps
// the libzpool import live between requests. Only the active writer gets
// write and flush callbacks. Close it before direct device access.
export function inspectPool(owner, run, writer = false) {
    // Bound a single libzpool import. Leave execution headroom for
    // spa_export and never restart in the middle of an operation.
    let queries = 0;
    let wrote = false;
    let reply = Promise.withResolvers();
    const reader = guest(owner.create, undefined, ['/sbin/sh', '-c', '/sbin/zvolctl --inspect']);
    reader.mountUsr = true;
    reader.disk = {size: owner.disk.size, read: (...args) => owner.disk.read(...args)};
    reader.zvol = true;
    if (writer) {
        reader.writer = true;
        reader.disk.extents = owner.disk.extents;
        reader.disk.write = (...args) => {
            wrote = true;
            return owner.disk.write(...args);
        };
        reader.disk.flush = () => owner.disk.flush();
    }
    reader.exchange = async view => {
        const next = Promise.withResolvers();
        reply.resolve({data: view().slice(), send: next.resolve});
        const data = await next.promise;
        if (!data) return -5;
        view().set(data);
        return 0;
    };
    const done = run(reader).then(({result}) => {
        if (result.exitCode !== 0) console.warn('Inspector stopped', result.limit ?? result.event, result.instructions, result.output);
    }, error => console.warn('Inspector failed', error)).finally(() => reply.resolve(null));
    return {
        writer,
        wrote: () => wrote,
        needsExport: () => queries >= 256 || reader.vm.count() >= 1_000_000_000n,
        async query(view) {
            const current = await reply.promise;
            if (!current) return -5;
            reply = Promise.withResolvers();
            current.send(view().slice());
            const response = await reply.promise;
            if (!response) return -5;
            queries++;
            view().set(response.data);
            return 0;
        },
        async close() {
            (await reply.promise)?.send(null);
            await done;
        }
    };
}
