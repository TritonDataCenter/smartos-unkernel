import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readSync, readFileSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';
import {amd64Args} from '../process.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const boot = wasm('boot'), cpu = wasm('cpu');
const pi = {skip: !process.env.PI};
const zone = 'com.sun:zones:status';
const base = 0x53455600, bind = base + 2, subscribe = base + 4;

async function run(runtime) {
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
        return await start(boot, 128, read, {guest: runtime});
    } finally {
        closeSync(fd);
    }
}

test('amd64 sysevent ioctl rejects high argument pointers', () => {
    const regs = [3n, BigInt(bind), 4096n, -1n, -1n, -1n];
    const vm = {ax: () => 54n, arg64: i => regs[i]};
    assert.equal(amd64Args(vm)[2], 4096);
    regs[2] += 1n << 32n;
    assert.equal(amd64Args(vm), undefined);
});

test('channel metadata follows open descriptions across dup, fork and exec', pi, async () => {
    for (const bits of [32, 64]) {
        const {vm} = guest(cpu);
        const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
        const words = new Uint32Array(page.buffer, page.byteOffset, 1024);
        const text = (s, offset = 128) => {
            page.set(new TextEncoder().encode(s + '\0'), offset);
            return 4096 + offset;
        };
        await run({vm, enter(sys) {
            sys.commitExec(bits);
            const f = sys.fileCall;
            const open = () => f(5, text('/dev/sysevent'), 2);
            const inspector = f(5, text('/devices/pseudo/sysevent@0:sysevent'), 2);
            const a = open(), b = open();
            assert.ok(inspector >= 3 && a > inspector && b > a);
            const ioctl = (fd, op, ...args) => {
                words.set(args);
                return f(54, fd, op, 4096);
            };
            const attach = (fd, name, flags = 0) =>
                ioctl(fd, bind, text(name), 0, name.length + 1, flags);
            function info(name, n = 64) {
                words.fill(0xffffffff, 64, 81);
                return ioctl(inspector, base + 7, text(name), 0, name.length + 1, 4352, 0, n);
            }
            assert.equal(f(3, a, 4096, 1), -6);
            assert.equal(f(4, a, 4096, 1), -6);
            assert.equal(ioctl(a, subscribe), -6);
            assert.equal(f(54, a, bind, 8192), -14);
            assert.equal(ioctl(a, bind, 4096, 1, 5, 1), -14);
            assert.equal(ioctl(a, bind, text('hello'), 0, 5, 1), -22);
            assert.equal(attach(a, 'x\0y', 1), -22);
            assert.equal(attach(a, 'x/y', 1), -22);
            assert.equal(attach(a, 'x'.repeat(128), 1), -22);
            assert.equal(attach(a, 'x', 3), -48);
            assert.equal(attach(a, 'x'), -2);
            assert.equal(attach(a, 'x', 1), 0);
            assert.equal(attach(a, zone), -16);
            assert.equal(attach(b, 'x'), 0);
            assert.equal(ioctl(a, base + 1), -22); // missing publish flags
            assert.equal(ioctl(a, subscribe, 0, 0, 0), -22); // malformed SID
            assert.equal(info('x', 63), -79);
            assert.equal(info('x'), 0);
            assert.equal(words[65], 64); // cd_suboffs
            assert.equal(words[75], 0); // cd_nsub
            assert.equal(words[77], 2); // cd_nbinds
            assert.equal(words[80], 0xffffffff);
            const names = new TextEncoder().encode(zone + '\0x\0\0');
            assert.equal(ioctl(inspector, base + 6, 0, 0, 0, 4352, 0, names.length - 1), -79);
            assert.equal(ioctl(inspector, base + 6, 0, 0, 0, 4352, 1, names.length), -14);
            assert.equal(ioctl(inspector, base + 6, 0, 0, 0, 4352, 0, names.length), 0);
            assert.deepEqual(page.slice(256, 256 + names.length), names);
            const alias = f(62, a, 0, 9);
            assert.ok(alias >= 9);
            assert.equal(f(6, a), 0);
            assert.equal(sys.fork32(0, 0), 2);
            assert.equal(f(6, alias), 0);
            assert.equal(info('x'), 0);
            assert.equal(words[77], 2);
            sys.finishChild(0);
            assert.equal(f(6, alias), 0);
            assert.equal(info('x'), 0);
            assert.equal(words[77], 1);
            assert.equal(f(62, b, 2, 1), 0); // F_SETFD FD_CLOEXEC
            sys.commitExec(bits);
            assert.equal(info('x'), -2);
            assert.equal(info(zone), 0);
            assert.equal(words[77], 1); // the kernel's permanent binding
            const handles = Array.from({length:16}, open);
            for (const [i, fd] of handles.entries())
                assert.equal(attach(fd, 'event' + i, 1), i === 15 ? -12 : 0);
            assert.equal(f(6, handles[0]), 0);
            assert.equal(attach(handles[15], 'event15', 1), 0);
            for (const fd of handles.slice(1)) assert.equal(f(6, fd), 0);
            assert.equal(sys.methodCred(23, 66), 0);
            assert.equal(open(), -13);
            assert.equal(info(zone), -13);
        }});
    }
});

// Native libsysevent layout with one packed string attribute.
function publication(vm, addr) {
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(BigInt(addr), 6)), 4096);
    const words = new Uint32Array(page.buffer, page.byteOffset, 1024);
    const put = (off, text) => page.set(new TextEncoder().encode(text + '\0'), off);
    put(128, '/dev/sysevent');
    put(256, zone);
    words.set([addr + 256, 0, zone.length + 1, 0]);
    const event = words.subarray(128);
    event[5] = 1; // SE_PACKED_BUF
    event[8] = 56; // payload beyond sizeof (sysevent_impl_t)
    event[9] = 56 | (64 << 16);
    put(512 + 48, 'EC_test');
    put(512 + 56, 'test');
    put(512 + 64, 'TEST:usr:probe:1');
    event.set([256, 0, 1, 32, 5, 1, 9], 22); // native nvlist, DATA_TYPE_STRING
    put(512 + 116, 'name');
    put(512 + 124, 'demo');
    return {words, event, put};
}

test('stock zone subscriber reports two publications and the shell can still spawn ps', pi, async () => {
    const calls = [], doors = [];
    let paused = false, published = 0, spawns = 0;
    const runtime = guest(cpu, (_, call, args, vm) => {
        if (call === 29) paused = true;
        if (call === 143) assert.ok(++spawns < 10, 'spawn retry loop');
        // Issue test SEV_PUBLISH requests at two shell terminal ioctls.
        // The subscriber, callback, event decoding and replies are stock.
        if (paused && call === 54 && published < 2 &&
            (runtime.kernel.identity(20) & 0xffffffffn) === 1n) {
            const addr = 4096 * ++published;
            const {words} = publication(vm, addr);
            const f = runtime.kernel.fileCall;
            const fd = f(5, addr + 128, 2);
            assert.ok(fd >= 3);
            assert.equal(f(54, fd, bind, addr), 0);
            words.set([addr + 512, 0, 136, 2]);
            args.splice(0, 3, fd, base + 1, addr);
            return;
        }
        if (call === 201) doors.push([args[5], args[0], args[2]]);
        if (call !== 54 || ![bind, subscribe].includes(args[1])) return;
        const n = args[1] === bind ? 16 : 32;
        const bytes = Uint8Array.from({length:n}, (_, i) => vm.load8(args[2] + i));
        const [ptr, high, length, ...tail] = new Uint32Array(bytes.buffer);
        assert.equal(high, 0);
        assert.ok(length > 1 && length <= 128);
        const name = Uint8Array.from({length}, (_, i) => vm.load8(ptr + i));
        calls.push([args[1], new TextDecoder().decode(name), ...tail]);
    }, ['/sbin/sh', '-c', '/usr/sbin/sysevent -rj -c ' + zone + '; ps -ef']);
    runtime.mountUsr = runtime.multi = true;
    const {result} = await run(runtime);
    assert.deepEqual(calls[0], [bind, zone + '\0', 0]);
    assert.equal(calls.length, 2);
    const [op, sid, low, high, length, door, flags] = calls[1];
    assert.match(sid, /^sysevent-\d+\0$/);
    assert.deepEqual([op, low, high, length, flags], [subscribe, 0, 0, 0, 0]);
    assert.ok(door >= 3);
    assert.ok(doors.some(([op, , flags]) => op === 0 && flags === 0xc0));
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.ok(result.servers.includes(2));
    assert.equal(result.doorCalls, 2);
    assert.match(result.output, /\n\s*root\s+3\s+1\s+.*ps -ef/);
    const records = result.output.split('\n').filter(line => line.startsWith('{')).map(line => JSON.parse(line));
    assert.deepEqual(records.map(record => record.type), ['ready', 'event', 'event']);
    for (const {date, ...record} of records.slice(1))
        assert.deepEqual(record, {type:'event', vendor:'TEST', publisher:'probe',
            class:'EC_test', subclass:'test', pid:1, data:{name:'demo'}, channel:zone});
});

test('event filters, malformed publications, close and revoke follow the binding', pi, async () => {
    for (const bits of [32, 64]) {
        const {vm} = guest(cpu);
        const {words, event, put} = publication(vm, 4096);
        await run({vm, enter(sys) {
            sys.commitExec(bits);
            const f = sys.fileCall;
            const a = f(5, 4224, 2), b = f(5, 4224, 2);
            for (const fd of [a, b]) assert.equal(f(54, fd, bind, 4096), 0);
            const door = sys.doorControl(0, 42, 7, 0xc0);
            put(192, 'watch');
            put(224, 'EC_test');
            const ioctl = (fd, op, ...args) => {
                words.set(args);
                return f(54, fd, op, 4096);
            };
            const add = (fd, d = door) => ioctl(fd, subscribe, 4288, 0, 6, 4320, 0, 8, d, 0);
            const info = () => ioctl(b, base + 7, 4352, 0, zone.length + 1, 5120, 0, 256);
            const publish = () => ioctl(b, base + 1, 4608, 0, 136, 2);
            assert.equal(add(a, -1), -9);
            assert.equal(add(a), 0);
            assert.equal(add(b), -17);
            assert.equal(info(), 0);
            assert.equal(words[267], 1);
            assert.equal(words[275], 1);
            assert.equal(ioctl(b, base + 5, 0, 0, 0), -2);
            assert.equal(ioctl(b, base + 1, 4608, 1, 136, 2), -14);
            assert.equal(ioctl(b, base + 1, 4608, 0, 136, 3), -22);
            for (const index of [4, 5, 8, 9, 10, 11, 22]) {
                const saved = event[index];
                event[index] = 0xffffffff;
                assert.ok(publish() < 0, 'invalid word ' + index);
                event[index] = saved;
            }
            put(560, 'EC_else');
            assert.equal(publish(), 0);
            put(560, 'EC_test');
            assert.equal(publish(), -11); // server not parked yet
            assert.equal(ioctl(a, base + 5, 4288, 0, 6), 0);
            assert.equal(add(a), 0);
            const alias = f(62, a, 0, 9);
            assert.equal(f(6, a), 0);
            assert.equal(publish(), -11);
            assert.equal(f(6, alias), 0);
            assert.equal(publish(), 0);
            assert.equal(add(b), 0);
            assert.equal(sys.doorControl(1, door), 0);
            assert.equal(info(), 0);
            assert.equal(words[267], 0);
        }});
    }
});

test('legacy registration checks all three amd64 pointers', () => {
    for (const op of [5n, 6n]) for (const i of [2, 3, 4]) {
        const regs = [15n, op, 4096n, 0n, 4224n, -1n];
        const vm = {ax: () => 152n, arg64: i => regs[i]};
        assert.equal(amd64Args(vm)[4], 4224);
        regs[i] += 1n << 32n;
        assert.equal(amd64Args(vm), undefined);
    }
});

test('legacy subscriber IDs belong to the opener and are released at exit', pi, async () => {
    for (const bits of [32, 64]) {
        const {vm} = guest(cpu);
        const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
        const words = new Uint32Array(page.buffer, page.byteOffset, 5);
        const name = new TextEncoder().encode('syseventd_channel\0');
        page.set(name, 128);
        await run({vm, enter(sys) {
            sys.commitExec(bits);
            const register = (op, id = 0, type = 0, size = 0) => {
                words.set([size, name.length, id, op, type]);
                return sys.processInfo(152, 15, 6, 4224, 0, 4096);
            };
            assert.equal(sys.processInfo(152, 15, 6, 4224, 0, 8192), -14);
            assert.equal(register(5), -2);
            page[128] = 0;
            assert.equal(register(3), -48);
            page.set(name, 128);
            assert.equal(register(3), 0);
            assert.equal(register(5, 0, 1), -48);
            assert.equal(register(5), 0);
            assert.equal(words[2], 1);
            assert.equal(register(5), -16);
            assert.equal(register(0, 1, 0, 72), -9); // callback door not attached
            assert.equal(sys.fork32(0, 0), 2);
            assert.equal(register(6, 1), -2);
            assert.equal(register(4), -2);
            assert.equal(register(3), 0);
            assert.equal(register(5), 0);
            assert.equal(words[2], 2);
            sys.finishChild(0);
            assert.equal(register(3), 0);
            assert.equal(register(5), 0);
            assert.equal(words[2], 2);
            assert.equal(register(6, 0), -22);
            assert.equal(register(6, 101), -22);
            assert.equal(register(6, 1), 0);
            assert.equal(register(4), 0);
            assert.equal(register(6, 2), 0);
            assert.equal(register(4), 0);
            assert.equal(register(4), -2);
            for (let i = 0; i < 100; i++) assert.equal(register(3), 0);
            assert.equal(register(3), -16);
            assert.equal(sys.methodCred(23, 66), 0);
            assert.equal(register(5), -1);
        }});
    }
});
