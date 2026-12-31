// A completed early boot deliberately exits inside startup. Propagate traps
// and unexpected returns separately so they cannot look like success.
export function start(module, mib = 16) {
    if (!Number.isInteger(mib) || mib < 4 || mib > 128)
        throw new RangeError('Choose 4 to 128 MiB of heap');
    const halt = Symbol('early boot halt');
    const events = [];
    const {exports: kernel} = new WebAssembly.Instance(module, {host: {
        report(stage, a, b) { events.push([stage, a, b]); },
        stop() { throw halt; }
    }});
    try {
        kernel.boot(mib);
    } catch (error) {
        if (error !== halt) throw error;
        return events;
    }
    throw Error('Kernel returned from main');
}

export function formatBoot(events) {
    return events.map(([stage, a, b]) => {
        switch (stage) {
            case 1: return 'illumos main → startup · CPU ' + a + ' · thread ' + b;
            case 2: return 'Locality group ' + a + ' · ' + b + ' CPU online';
            case 3: return 'vmem · ' + a + ' pages · ' + b + ' bytes free';
            case 4: return 'kmem · ' + a + ' caches · ' + b + ' heap bytes in use';
            case 5: return 'CPU 0 dispatcher · ' + a + ' priority levels · ' + b + ' queued';
            default: throw Error('Unknown boot stage ' + stage);
        }
    }).join('\n');
}
