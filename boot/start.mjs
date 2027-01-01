import {inspectPool} from './inspect.mjs';
import {blockIO} from './block.mjs';
import {transport} from './transport.mjs';
import {random} from '../process.mjs';
import {continuations} from './continuations.mjs';
import {stacks} from './stacks.mjs';

const realtime = {
    now: () => performance.now(),
    idle: ns => new Promise(resolve => setTimeout(resolve, Math.ceil(Number(ns) / 1e6)))
};

// A completed early boot deliberately exits inside startup. Propagate traps
// and unexpected returns separately so they cannot look like success.
export async function start(module, mib = 128, read, {clock = realtime, guest} = {}) {
    if (!Number.isInteger(mib) || mib < 4 || mib > 8192)
        throw new RangeError('Choose 4 to 8192 MiB of heap');
    const bridge = continuations(module);
    if (mib > (bridge.maxMiB ?? 8192))
        throw new RangeError('Compatibility mode supports up to 2 GiB of kernel heap.');
    const threads = stacks(bridge);
    const origin = clock.now();
    const halt = Symbol('early boot halt');
    const events = [];
    const files = new Map();
    let result;
    const program = guest?.program ?? '/sbin/init';
    const paths = {6: program, 7: '/lib/ld.so.1'};
    // Explicit browser choices permit a pool on either disk. Backends
    // without the boolean selector retain plain block I/O only.
    const poolDisk = typeof guest?.zvol === 'boolean' && !guest.exchange;
    let inspector;
    async function block(op, offset, ptr, size) {
        const view = () => new Uint8Array(kernel.memory.buffer, Number(ptr), size);
        if (op === 4) return guest.exchange(view);
        // The mounted pool has one reader/writer. Export it before any
        // direct disk access (including zvolctl reading import labels).
        if (inspector && ((op === 0 && inspector.writer) || op === 1 || op === 5 ||
            ((op === 3 || op === 6) && (inspector.writer !== (op === 6) || inspector.needsExport(view))))) {
            await inspector.close();
            inspector = undefined;
        }
        if (op === 3 || op === 6) {
            if (op === 6 && (!poolDisk || !guest.disk?.write)) return -5;
            inspector ??= inspectPool(guest, isolated => start(module, 32, read, {guest: isolated}), op === 6);
            return inspector.query(view);
        }
        if (op === 5) {
            if (!poolDisk || !guest.disk?.write) return -5;
            const writer = inspectPool(guest, isolated => start(module, 32, read, {guest: isolated}), true);
            try {
                const error = await writer.query(view);
                return error || Number(writer.wrote());
            } finally {
                await writer.close();
            }
        }
        return blockIO(guest?.disk, kernel.memory, op, offset, ptr, size);
    }
    const user = {
        load8: addr => guest?.vm?.load8(addr) ?? -1,
        random: (ptr, len) => random(guest.vm, ptr >>> 0, len >>> 0, 0),
        reg32: i => guest?.vm?.reg32(i) ?? 0,
        store: (addr, b) => guest?.vm?.store(addr, b) ?? -1,
        segment(addr, length, ptr, size, prot) {
            guest.segment(addr >>> 0, length,
                new Uint8Array(kernel.memory.buffer, Number(ptr), size), prot);
        }
    };
    const {exports: kernel} = new WebAssembly.Instance(module, {user, host: {
        enter: bridge.suspend(async () => {
            if (guest) guest.idle = ns => clock.idle(ns > 60_000_000_000n ? 60_000_000_000n : ns);
            result = await guest?.enter(kernel, files, events, bridge.promising);
        }),
        park: threads.park,
        block: bridge.suspend(block),
        tcp(...args) {
            const n = transport(guest?.network, kernel.memory, ...args);
            // CONSUME alone advances the receive queue. A peek gives
            // no execution credit, even when repeated on a full socket.
            if (args[0] === 4 && n > 0)
                guest.networkBytes = (guest.networkBytes ?? 0) + n;
            return n;
        },
        now: () => BigInt(Math.trunc((clock.now() - origin) * 1e6)),
        seconds: () => BigInt(Math.floor(Date.now() / 1000)),
        wallMillis: () => BigInt(Date.now()),
        idle: bridge.suspend(async ns => {
            const control = guest?.control ?? guest;
            if (control?.pause && control.canStop) return control.pause(ns);
            await clock.idle(ns);
            return 0;
        }),
        read(offset, ptr, size) {
            const dst = new Uint8Array(kernel.memory.buffer, Number(ptr), size);
            if (!read || read(offset >>> 0, dst) !== size)
                throw Error('Short read from boot archive');
        },
        report(stage, first, second) {
            // Heap byte counts and addresses may exceed the i32 range.
            const a = Number(first), b = Number(second);
            if (stage === 15)
                throw Error('Could not reserve ' + a + ' MiB for the kernel. Choose a smaller heap in Settings.');
            // Copy before boot_ufs releases the resident buffer.
            if (stage === 13) {
                const line = new TextDecoder().decode(new Uint8Array(kernel.memory.buffer, a, b));
                guest.script = line.split(/ +/, 2).filter(Boolean);
                return;
            }
            if (stage === 14) {
                guest.linker64 = new Uint8Array(kernel.memory.buffer, a, b).slice();
                return;
            }
            if (stage === 12) {
                guest.image = new Uint8Array(kernel.memory.buffer, a, b).slice();
                return;
            }
            if (paths[stage])
                files.set(paths[stage], new Uint8Array(kernel.memory.buffer, a, b).slice());
            events.push([stage, a, b]);
        },
        stop() { throw halt; }
    }});
    bridge.setup?.(kernel);
    if (guest?.disk) kernel.attachDisk(BigInt(guest.disk.size),
        guest.exchange ? (guest.writer ? 3 : 2) : poolDisk ? (guest.zvol ? 1 : 4) : 0,
        guest.disk.extents === 0);
    const name = new TextEncoder().encode(program + '\0');
    if (!program.startsWith('/') || program.includes('\0') || name.length > 1024)
        throw RangeError('Invalid guest executable path');
    new Uint8Array(kernel.memory.buffer, Number(kernel.programName()), name.length).set(name);
    try {
        await threads.run(kernel, mib, Number(Boolean(read)));
    } catch (error) {
        if (error !== halt) throw error;
        return {events, files, result};
    } finally {
        await inspector?.close();
    }
    throw Error('Kernel returned from main');
}

export function formatBoot(events, program = '/sbin/init') {
    const paths = {6: program, 7: '/lib/ld.so.1'};
    return events.map(([stage, a, b]) => {
        switch (stage) {
            case 1: return 'illumos main → startup · CPU ' + a + ' · LWP ' + b;
            case 2: return 'Locality group ' + a + ' · ' + b + ' CPU online';
            case 3: return 'vmem · ' + a + ' pages · ' + b + ' bytes free';
            case 4: return 'kmem · ' + a + ' caches · ' + b + ' heap bytes in use';
            case 5: return 'CPU 0 dispatcher · ' + a + ' priority levels · ' + b + ' queued';
            case 6:
            case 7: return 'boot_ufs · ' + paths[stage] + ' · ' + b + ' bytes';
            case 8: return 'swtch · kthread ' + a + ' → ' + b;
            case 9: return 'CPU 0 · ' + a + ' context switches · ' + b + ' queued';
            case 10: return 'cv_signal · kthread ' + a + ' woke with ' + b + ' ticks left';
            case 11: return 'Timer · kthread ' + a + ' woke after ' + b + ' ms';
            default: throw Error('Unknown boot stage ' + stage);
        }
    }).join('\n');
}

// FileReaderSync is expensive for SQLite's repeated 1 KiB reads.
// Each worker owns at most 32 MiB of immutable, aligned archive chunks.
export function cachedDisk(readChunk, capacity = 512) {
    const cache = new Map();
    const chunk = 65536;
    return (offset, dst) => {
        let n = 0;
        while (n < dst.length) {
            const start = offset - offset % chunk;
            let bytes = cache.get(start);
            if (bytes) {
                cache.delete(start);
            } else {
                bytes = readChunk(start, chunk);
                if (cache.size >= capacity) cache.delete(cache.keys().next().value);
            }
            cache.set(start, bytes);
            const available = bytes.length - (offset - start);
            if (available <= 0) break;
            const size = Math.min(dst.length - n, available);
            dst.set(bytes.subarray(offset - start, offset - start + size), n);
            n += size;
            offset += size;
        }
        return n;
    };
}
