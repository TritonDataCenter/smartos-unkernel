// i386 spawn(2) uses offset/count pairs in two packed buffers.
// See sys/spawn_impl.h and spawn_args_verify in common/os/spawn.c.
import {PAGE} from './image.mjs';

function copy(vm, addr, size) {
    if (!addr || addr < 0 || addr + size > 2 ** 32) return;
    const bytes = new Uint8Array(size);
    for (let i = 0; i < size; i++) {
        const byte = vm.load8(addr + i);
        if (byte < 0) return;
        bytes[i] = byte;
    }
    return bytes;
}

function vector(bytes, start, end, count) {
    if (count > 256 || count > end - start) return;
    const strings = [], decoder = new TextDecoder();
    for (let i = 0; i < count; i++) {
        const nul = bytes.indexOf(0, start);
        if (nul < start || nul >= end) return;
        strings.push(decoder.decode(bytes.subarray(start, nul)));
        start = nul + 1;
    }
    if (start === end) return strings;
}

export function spawnArgs(vm, [, param, length, addr, size]) {
    if (param || length) {
        if (length !== 112 && length !== 48) return -48;
        const bytes = copy(vm, param, length);
        if (!bytes) return -14;
        const header = new DataView(bytes.buffer);
        const data = length - 48;
        if (header.getUint32(0, true) !== length || header.getUint32(4, true) !== data)
            return -22;
        // Only default attributes and no file actions, scheduler or PATH search.
        if (header.getUint32(8, true) || header.getUint32(12, true) !== data ||
            bytes.subarray(16).some(b => b !== 0)) return -48;
    }
    if (size < 24) return -22;
    if (size > PAGE + 24) return -7;
    const bytes = copy(vm, addr, size);
    if (!bytes) return -14;
    const view = new DataView(bytes.buffer);
    const word = i => view.getUint32(i * 4, true);
    const arg = 24 + word(2), env = 24 + word(4);
    if (word(0) !== size || word(1) !== size - 24 || arg > env || env > size)
        return -22;
    const argv = vector(bytes, arg, env, word(3));
    const environment = vector(bytes, env, size, word(5));
    return argv && environment ? {argv, environment} : -22;
}
