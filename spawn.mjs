// Both x86 ABIs of spawn(2) uses offset/count pairs in two packed buffers.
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

// Decode the common layout produced by posix_spawn for a resolved path.
// Restrict dup2 to independent sources so all actions can be checked
// before forking, including descriptors that close on fork.
function attributes(vm, param, length) {
    if (!param && !length) return {};
    if (length < 48 || length > PAGE) return -48;
    const bytes = copy(vm, param, length);
    if (!bytes) return -14;
    const view = new DataView(bytes.buffer);
    const word = i => view.getUint32(i * 4, true);
    if (word(0) !== length || word(1) !== length - 48) return -22;
    const attr = word(3), count = word(5);
    if (word(2) || ![0, 64].includes(attr) || attr > length - 48 ||
        word(10) || word(11) || count > 3) return -48;
    const result = {};
    if (attr) {
        // POSIX_SPAWN_SETSIGDEF for SIGPIPE, used by Rust Command.
        if (word(12) === 4 && word(16) === 0x1000) {
            result.resetPipe = true;
            bytes.fill(0, 48, 52);
            bytes.fill(0, 64, 68);
        }
        if (bytes.subarray(48, 112).some(Boolean)) return -48;
    }
    if (!count) return word(4) || length !== 48 + attr ? -48 : result;
    const end = attr + 28 * count;
    if (word(4) !== attr || end > length - 48) return -22;
    // libc can append a shell and empty PATH even for an absolute name.
    if (word(7) || word(9)) {
        if (word(6) !== end || !word(7) || word(8) !== end + word(7) ||
            word(9) !== 1 || word(8) + 1 !== length - 48 ||
            bytes[length - 2] || bytes[length - 1]) return -48;
    } else if (length !== 48 + end) return -22;
    result.dup = [];
    for (let i = 0; i < count; i++) {
        const j = (48 + attr) / 4 + 7 * i;
        if (word(j) !== 28 || word(j + 1) !== 2 || word(j + 2) ||
            word(j + 3) || word(j + 4)) return -48;
        const from = word(j + 5), to = word(j + 6);
        if (from < 3 || to > 2) return -48;
        result.dup.push([from, to]);
    }
    return result;
}

export function spawnArgs(vm, [, param, length, addr, size]) {
    const attrs = attributes(vm, param, length);
    if (typeof attrs === 'number') return attrs;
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
    return argv && environment ? {argv, environment, ...attrs} : -22;
}
