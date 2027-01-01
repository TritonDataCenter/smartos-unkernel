import {guest} from '../exec.mjs';

// Only one ioctl can be in flight on the worker. An isolated guest keeps
// the real read-only libzpool import live between requests. Stop it before
// the first write to the disk so no cached blocks can outlive a mutation.
export function inspectPool(owner, run) {
    let reply = Promise.withResolvers();
    const reader = guest(owner.create, undefined, ['/sbin/sh', '-c', '/sbin/zvolctl --inspect']);
    reader.mountUsr = true;
    reader.disk = {size: owner.disk.size, read: (...args) => owner.disk.read(...args)};
    reader.zvol = true;
    reader.exchange = async view => {
        const next = Promise.withResolvers();
        reply.resolve({data: view().slice(), send: next.resolve});
        const data = await next.promise;
        if (!data) return -5;
        view().set(data);
        return 0;
    };
    const done = run(reader).then(({result}) => {
        if (result.exitCode !== 0) console.warn('Inspector stopped', result.output);
    }, error => console.warn('Inspector failed', error)).finally(() => reply.resolve(null));
    return {
        async query(view) {
            const current = await reply.promise;
            if (!current) return -5;
            reply = Promise.withResolvers();
            current.send(view().slice());
            const response = await reply.promise;
            if (!response) return -5;
            view().set(response.data);
            return 0;
        },
        async close() {
            (await reply.promise)?.send(null);
            await done;
        }
    };
}
