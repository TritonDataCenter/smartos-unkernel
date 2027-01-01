// Each kernel owns one disk. Never let the backend retain a wasm view
// while opening an extent asynchronously. Match the operations in disk.c.
export async function blockIO(disk, memory, op, offset, ptr, length) {
    if (!disk) return -6; // ENXIO
    try {
        if (op === 2) {
            await disk.flush();
            return 0;
        }
        const off = Number(offset);
        if ((op !== 0 && op !== 1) || !Number.isSafeInteger(off) ||
            off < 0 || off > disk.size - length || length < 0 || length > 65536) return -22;
        const view = () => new Uint8Array(memory.buffer, Number(ptr), length);
        if (op === 1) {
            await disk.write(off, [view().slice()]);
            // Restart and tab closure may terminate the worker without a
            // shutdown callback. Acknowledge only flushed writes.
            await disk.flush();
        } else {
            const bytes = new Uint8Array(length);
            await disk.read(off, [bytes]);
            view().set(bytes);
        }
        return 0;
    } catch (error) {
        return error.name === 'QuotaExceededError' ? -28 : -5;
    }
}
