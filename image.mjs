export const PAGE = 4096;
const BASE = 0xd0000000;
export const TOP = 0xe0000000;
export const STACK = 16 * PAGE;

export function page(vm, va, flags) {
    const ptr = vm.map(BigInt(va), flags);
    if (!ptr) throw Error('Cannot map page at 0x' + va.toString(16));
    return new Uint8Array(vm.memory.buffer, Number(ptr), PAGE);
}

// PROT_NONE reserves address space without allocating frames. V8 commits
// private, zero-filled pages inside that reservation using MAP_FIXED.
export function commitAnonymous(vm, mappings, [addr, length, prot, flags, fd, offset]) {
    if ((flags & ~0x80000040) !== 0x112 || fd !== 0xffffffff || offset ||
        !length || addr % PAGE || prot > 7 || (prot && !(prot & 1))) return -22;
    if (!mappings.some(m => m.prot === 0 && addr >= m.base &&
        addr + length <= m.base + Math.ceil(m.length / PAGE) * PAGE)) return -12;
    const rc = vm.unmap32(addr, length);
    if (rc) return rc;
    if (prot) {
        const permissions = 4 | (prot & 2) | (prot >> 2);
        for (let i = 0; i < length; i += PAGE) {
            if (!vm.map(BigInt(addr + i), permissions)) {
                if (i) vm.unmap32(addr, i);
                return -12;
            }
        }
    }
    return addr;
}

// Load the two ELF32 objects the kernel maps for a dynamic exec.
export function load(vm, bytes, base) {
    const elf = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    const u16 = i => elf.getUint16(i, true);
    const u32 = i => elf.getUint32(i, true);
    if (u32(0) !== 0x464c457f || u16(4) !== 0x0101 ||
        u16(16) !== (base ? 3 : 2) || u16(18) !== 3 || u16(42) !== 32)
        throw Error('Expected an i386 ELF executable and interpreter');
    const image = {entry: base + u32(24), count: u16(44)};
    let executable = false;
    for (let i = 0; i < image.count; i++) {
        const p = u32(28) + 32 * i;
        const type = u32(p), offset = u32(p + 4), va = base + u32(p + 8);
        const size = u32(p + 16), length = u32(p + 20), flags = u32(p + 24) & 7;
        if (type === 0x6ffffffc) { // PT_SUNWDTRACE, see illumos dtrace_safe_phdr
            if (length < 64 || flags !== 7 || va + length > TOP)
                throw Error('Invalid PT_SUNWDTRACE');
            image.thread = va;
        }
        if (type === 6) image.phdr = va;
        if (type === 3) {
            if (!size || bytes[offset + size - 1] !== 0) throw Error('Invalid PT_INTERP');
            image.interp = new TextDecoder().decode(bytes.subarray(offset, offset + size - 1));
        }
        if (type !== 1) continue;
        if (size > length || size + offset > bytes.length || va + length > TOP ||
            va % PAGE !== offset % PAGE)
            throw Error('Invalid PT_LOAD');
        image.end = Math.max(image.end ?? 0, va + length);
        if (flags & 2) image.data ??= va;
        if ((flags & 1) && image.entry >= va && image.entry < va + size)
            executable = true;
        for (let pos = -(va % PAGE); pos < length; pos += PAGE) {
            const dest = page(vm, va + pos, flags);
            if (pos < size)
                dest.set(bytes.subarray(offset + pos, offset + Math.min(size, pos + PAGE)));
        }
    }
    if (!executable) throw Error('Invalid entry point');
    return image;
}

// Initial stack consumed by usr/src/cmd/sgs/rtld/i386/boot.S.
function stack(vm, app, linker, program, argv, environment) {
    for (let i = STACK / PAGE; i > 1; i--) page(vm, TOP - i * PAGE, 6);
    const last = page(vm, TOP - PAGE, 6);
    const platform = TOP - 32, random = TOP - 16;
    let cursor = platform;
    const strings = array => array.map(arg => {
        if (typeof arg !== 'string' || arg.includes('\0')) throw Error('Invalid guest argument');
        const bytes = new TextEncoder().encode(arg + '\0');
        cursor -= bytes.length;
        if (cursor < TOP - PAGE) throw Error('Guest arguments too long');
        last.set(bytes, cursor % PAGE);
        return cursor;
    });
    const args = strings(argv);
    const env = strings(environment ?? (program === '/sbin/init' ? [] :
        ['PATH=/sbin:/usr/bin:/usr/sbin', 'HOME=/', 'LOGNAME=root', 'TERM=dumb', 'PS1=smartos# ']));
    const path = argv[0] === program ? args[0] : strings([program])[0];
    last.set(new TextEncoder().encode('i86pc\0'), platform % PAGE);
    crypto.getRandomValues(last.subarray(PAGE - 16));
    const words = [
        args.length, ...args, 0, ...env, 0, // argc, argv, environment
        3, app.phdr, 4, 32, 5, app.count, 6, PAGE, 7, BASE, 8, 0, 9, app.entry,
        25, random, 2000, 0, 2001, 0, 2002, 0, 2003, 0, 2008, platform,
        2009, 0, 2014, path, 2016, linker.data, 2017, 0, 0, 0
    ];
    const sp = Math.floor((cursor - words.length * 4) / 16) * 16;
    if (sp < TOP - PAGE) throw Error('Guest arguments too long');
    const data = new DataView(last.buffer, last.byteOffset + sp % PAGE);
    words.forEach((word, i) => data.setUint32(i * 4, word, true));
    return sp;
}

export function readPath(vm, ptr) {
    const bytes = [];
    for (let i = 0; i < 1024 && ptr + i < 2 ** 32; i++) {
        const byte = vm.load8(ptr + i);
        if (byte < 0) return;
        if (byte === 0) return new TextDecoder().decode(new Uint8Array(bytes));
        bytes.push(byte);
    }
}

export function initialize(vm, executable, interpreter, program, argv, environment) {
    const app = load(vm, executable, 0);
    if (!app.phdr || !['/lib/ld.so.1', '/usr/lib/ld.so.1'].includes(app.interp))
        throw Error('Unsupported i386 interpreter or missing PT_PHDR');
    const linker = load(vm, interpreter, BASE);
    if (!linker.data || !vm.start(BigInt(linker.entry), BigInt(stack(vm, app, linker, program, argv, environment)), 32))
        throw Error('Cannot initialize i386');
    if (linker.thread && vm.private32(1, linker.thread) < 0)
        throw Error('Cannot initialize i386 thread pointer');
    return {app, linker};
}

export function readVector(vm, ptr) {
    const args = [];
    if (ptr === 0) return args;
    for (let i = 0; i < 256; i++, ptr += 4) {
        if (ptr > 0xfffffffc) return;
        let p = 0;
        for (let j = 0; j < 4; j++) {
            const b = vm.load8(ptr + j);
            if (b < 0) return;
            p += b * 256 ** j;
        }
        if (p === 0) return args;
        const arg = readPath(vm, p);
        if (arg == null) return;
        args.push(arg);
    }
}
