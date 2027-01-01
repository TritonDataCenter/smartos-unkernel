import {guest} from '../exec.mjs';

// Only one ioctl can be in flight on the worker. An isolated guest keeps
// the libzpool import live between requests. Only the active writer gets
// write and flush callbacks. Close it before direct device access.
export function inspectPool(owner, run, writer = false) {
    // Bound a single libzpool import. Leave execution headroom for
    // spa_export and never restart in the middle of an operation.
    let queries = 0;
    let wrote = false, receiving = false, closing = false;
    // ZQ_MORE is a continuation of one native dmu_recv_stream call.
    const op = bytes => bytes.length >= 8 && (new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength)
        .getUint32(0, true) & 0x7fffffff);
    const more = bytes => op(bytes) === 52;
    // imgadm queries available space from another process while sending.
    // Keep this whitelist in sync with the read paths in zvol/inspect.h.
    const read = bytes => [1, 2, 3, 4, 5, 6, 8, 9, 10, 14, 15].includes(op(bytes));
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
        if (closing) return -5;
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
        // An interrupted receive must unwind before another mutation.
        needsExport: view => receiving ? !view || !(more(view()) || read(view())) :
            queries >= 256 || reader.vm.count() >= 1_000_000_000n,
        async query(view) {
            const interleaved = receiving && read(view());
            if (!interleaved && more(view()) !== receiving) return -5;
            const current = await reply.promise;
            if (!current) return -5;
            reply = Promise.withResolvers();
            const data = view().slice();
            // Count only bytes supplied by the source after a real
            // dmu_recv_stream refill. Empty retries earn no extra time.
            if (writer && receiving && !interleaved && data.length >= 24) {
                const q = new DataView(data.buffer, data.byteOffset, data.byteLength);
                const n = Number(q.getBigUint64(16, true));
                if (!q.getUint32(4, true) && n > 0 && n <= 65536) {
                    reader.receiveBytes = (reader.receiveBytes ?? 0) + n;
                    owner.receiveBytes = (owner.receiveBytes ?? 0) + n;
                }
            }
            current.send(data);
            const response = await reply.promise;
            if (!response) return -5;
            receiving = interleaved || more(response.data);
            queries++;
            view().set(response.data);
            return 0;
        },
        async close() {
            closing = true;
            (await reply.promise)?.send(null);
            await done;
        }
    };
}
