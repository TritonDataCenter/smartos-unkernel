import {processCall} from './process.mjs';
import {openArchive} from './archive.mjs';

const PAGE = 4096;
const BASE = 0xd0000000;
const TOP = 0xe0000000;
const STACK = 16 * PAGE;

function page(vm, va, flags) {
    const ptr = vm.map(BigInt(va), flags);
    if (!ptr) throw Error('Cannot map page at 0x' + va.toString(16));
    return new Uint8Array(vm.memory.buffer, Number(ptr), PAGE);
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
function stack(vm, app, linker, argv) {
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
    const env = argv[0] === '/sbin/init' ? [] :
        strings(['PATH=/sbin:/usr/bin', 'HOME=/', 'LOGNAME=root', 'TERM=dumb', 'PS1=smartos# ']);
    const path = args[0];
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

function readPath(vm, ptr) {
    const bytes = [];
    for (let i = 0; i < 1024 && ptr + i < 2 ** 32; i++) {
        const byte = vm.load8(ptr + i);
        if (byte < 0) return;
        if (byte === 0) return new TextDecoder().decode(new Uint8Array(bytes));
        bytes.push(byte);
    }
}

export async function probe(module, archive, kernel) {
    return probeFiles(module, await openArchive(archive), kernel);
}

export async function probeFiles(module, read, kernel) {
    const vm = new WebAssembly.Instance(module).exports;
    const sys = kernel && new WebAssembly.Instance(kernel, {user: {store: vm.store}}).exports;
    return execute(vm, sys, await read('/sbin/init'), await read('/lib/ld.so.1'));
}

function segment(vm, addr, length, bytes, prot) {
    const flags = 4 | (prot & 2) | ((prot & 4) >> 2);
    for (let off = 0; off < length; off += PAGE)
        page(vm, addr + off, flags).set(bytes.subarray(off, off + PAGE));
}

export function guest(cpu, trace, argv = ['/sbin/init'], readLine) {
    if (!argv.length) throw Error('Missing guest executable');
    const program = argv[0];
    const vm = new WebAssembly.Instance(cpu).exports;
    return {vm, program, segment: segment.bind(null, vm), enter: (sys, files, events) =>
        execute(vm, sys, files.get(program), files.get('/lib/ld.so.1'), trace, argv,
            readLine && (output => readLine(output, events)))};
}

function consoleText(sys) {
    return sys?.consoleSize ? new TextDecoder().decode(new Uint8Array(
        sys.memory.buffer, Number(sys.consoleBytes()), sys.consoleSize())) : '';
}

async function execute(vm, sys, executable, interpreter, trace, argv = ['/sbin/init'], readLine) {
    const app = load(vm, executable, 0);
    if (!app.phdr || !['/lib/ld.so.1', '/usr/lib/ld.so.1'].includes(app.interp))
        throw Error('Unsupported i386 interpreter or missing PT_PHDR');
    const linker = load(vm, interpreter, BASE);
    if (!linker.data || !vm.start(BigInt(linker.entry), BigInt(stack(vm, app, linker, argv)), 32))
        throw Error('Cannot initialize i386');
    if (linker.thread && vm.private32(1, linker.thread) < 0)
        throw Error('Cannot initialize i386 thread pointer');
    if (sys && !sys.initArenas()) throw Error('vmem_init failed');
    const queries = [], mappings = [], paths = [], objects = [];
    const fds = new Map(), opens = [];
    let event, args, exitCode, clocks = 0, origin = 0n;
    for (let step = 0; step <= 4096; step++) {
        event = vm.run(1_000_000);
        args = event === 256 ? Array.from({length: 6}, (_, i) => Number(vm.arg32(i))) : [];
        if (step === 4096 || vm.count() - origin >= 20_000_000n) break;
        if (event === 0) continue;
        trace?.(event, Number(vm.ax()), args, vm);
        if (event === 256 && vm.ax() === 1n) {
            exitCode = args[0] & 255;
            break;
        }
        if (event === 257 && vm.ax() === 3n && sys?.monotonic) {
            const now = sys.monotonic();
            vm.realtime(Number(now & 0xffffffffn), Number(now >> 32n));
            clocks++;
        } else if (event === 257 && vm.ax() === 5n) {
            const ms = Date.now();
            vm.realtime(Math.floor(ms / 1000), (ms % 1000) * 1_000_000);
            clocks++;
        } else if (sys && event === 256 && vm.ax() === 139n) {
            if (args.slice(0, 3).includes(-1) || ![5, 6, 513].includes(args[0])) break;
            const result = sys.query(...args.slice(0, 3));
            queries.push({cmd: args[0], result});
            vm.result32(result);
        } else if (sys && event === 256 && vm.ax() === 115n) {
            if (args.includes(-1)) break;
            const base = sys.reserve(...args);
            if (base < 0) break;
            const length = args[1], prot = args[2];
            const flags = 4 | (prot & 2) | ((prot & 4) >> 2);
            for (let off = 0; off < length; off += PAGE)
                page(vm, base + off, flags);
            mappings.push({base, length, prot});
            vm.result32(base);
        } else if (sys?.brk32 && event === 256 && vm.ax() === 17n) {
            vm.result32(sys.brk32(app.end, args[0]));
        } else if (sys?.identity && event === 256 && processCall(vm, sys, args, TOP, STACK)) {
            continue;
        } else if (sys?.mapObject && event === 256 && vm.ax() === 127n) {
            const result = sys.mapObject(...args);
            if (!result) objects.push(fds.get(args[0]));
            vm.result32(result);
        } else if (sys?.seek && event === 256 && (vm.ax() === 19n || vm.ax() === 175n)) {
            const wide = vm.ax() === 175n;
            const offset = wide ? BigInt(args[2] | 0) << 32n | BigInt(args[1]) : BigInt(args[1] | 0);
            const pos = sys.seek(args[0], offset, args[wide ? 3 : 2]);
            if (wide && pos >= 0) vm.pair32(BigInt(pos));
            else vm.result32(pos);
        } else if (sys?.fileCall && event === 256 && [3, 4, 5, 6, 10, 18, 28, 33, 54, 62, 90, 134, 183, 215, 217, 225, 237].includes(Number(vm.ax()))) {
            const call = Number(vm.ax());
            if (call === 183 && (args[1] !== 1 || args[2] || args[3])) break;
            const invoke = () => call === 183 ? sys.pollInput(args[0]) : sys.fileCall(call, ...args.slice(0, 3));
            let result = invoke();
            if ((call === 183 || call === 3) && result === -11) {
                if (!readLine) break;
                const line = await readLine(consoleText(sys));
                const bytes = new TextEncoder().encode(line == null ? '' : line + '\n');
                if (bytes.length > 4096) throw Error('Console line too long');
                new Uint8Array(sys.memory.buffer, Number(sys.lineBuffer()), bytes.length).set(bytes);
                if (sys.feed(bytes.length)) throw Error('Console buffer full');
                step = 0;
                origin = vm.count();
                result = invoke();
            }
            if (vm.ax() === 5n || vm.ax() === 225n) {
                const path = readPath(vm, args[0]);
                opens.push({path, result});
                if (result >= 0) fds.set(result, path);
            }
            if (result === 0 && vm.ax() === 6n) fds.delete(args[0]);
            vm.result32(result);
        } else if (sys?.config && event === 256 && vm.ax() === 137n) {
            const result = sys.config(args[0]);
            vm.result32(result);
        } else if (sys?.resolve && event === 256 && vm.ax() === 209n) {
            const path = readPath(vm, args[0]);
            const result = sys.resolve(...args.slice(0, 3));
            paths.push({path, result});
            vm.result32(result);
        } else if (sys?.identity && event === 256 && vm.ax() === 131n && args[2] === 7) {
            // No HAT large pages. libumem can retry using base pages.
            vm.result32(-48);
        } else if (sys && event === 256 && vm.ax() === 131n) {
            // memcntl(MC_ADVISE, MADV_WILLNEED) for the loader itself.
            if (args[2] !== 4 || args[3] !== 3 || args[4] || args[5] ||
                !vm.resident(args[0], args[1])) break;
            vm.result32(0);
        } else {
            break;
        }
    }
    const path = event === 256 && vm.ax() === 209n ? readPath(vm, args[0]) : undefined;
    const output = consoleText(sys);
    return {program: argv[0], exitCode, output, path, paths, opens, objects, args, queries, mappings, interpreter: app.interp, entry: linker.entry, clocks, event,
        pc: Number(vm.pc()), eax: Number(vm.ax()), fault: event === 2 ? Number(vm.fault()) : undefined,
        instructions: Number(vm.count())};
}

export function describe(result) {
    const hex = n => '0x' + n.toString(16);
    const names = {142: 'forksys', 115: 'mmap', 131: 'memcntl', 137: 'sysconfig', 139: 'systeminfo', 209: 'resolvepath'};
    const stop = result.event === 256
        ? 'System call ' + result.eax + (names[result.eax] ? ' (' + names[result.eax] + ')' : '')
        : 'kwemu event ' + result.event + (result.fault == null ? '' : ' at ' + hex(result.fault));
    return [
        'Mapped ' + result.program + ' and ' + result.interpreter,
        'Entered i386 runtime linker at ' + hex(result.entry),
        'Clock requests served · ' + result.clocks,
        ...result.queries.map(q => 'illumos systeminfo(' + q.cmd + ') returned ' + q.result),
        ...result.mappings.map(m => 'vmem reserved ' + m.length + ' bytes (rounded to pages) at ' + hex(m.base)),
        ...result.paths.map(p => 'resolvepath(' + p.path + ') returned ' + p.result),
        ...result.objects.map(path => 'mmapobj · ' + path),
        ...result.opens.map(o => 'open(' + o.path + ') returned ' + o.result),
        ...(result.output ? ['Console', result.output] : []),
        'Instructions retired by kwemu · ' + result.instructions,
        result.exitCode == null ? stop + ' · stopped at PC ' + hex(result.pc) : 'Exited with status ' + result.exitCode,
        ...(result.path ? ['Requested path · ' + result.path] : [])
    ].join('\n');
}
