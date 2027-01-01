import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readSync, readFileSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';
import {amd64Args} from '../process.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const boot = wasm('boot'), cpu = wasm('cpu');
const pi = {skip: !process.env.PI};

async function run(runtime, clock) {
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
        return await start(boot, 128, read, {guest: runtime, clock});
    } finally {
        closeSync(fd);
    }
}

test('the PI ping binary handles local and off-link numeric destinations', pi, async () => {
    const calls = [];
    const shell = guest(cpu, (event, call) => {
        if (event === 256 && [239, 241, 242].includes(call)) calls.push(call);
    }, ['/sbin/sh', '-c', [
        'ping 127.0.0.1', 'ping ::1', 'ping localhost',
        'ping 4.2.2.1', 'echo v4=$?', 'ping 2001:db8::1', 'echo v6=$?',
        'ping -ns 127.0.0.1 57 2'
    ].join('; ')]);
    shell.mountUsr = true;
    const {result} = await run(shell);
    assert.equal(result.exitCode, 0, result.output);
    assert.match(result.output, /127\.0\.0\.1 is alive\n::1 is alive\nlocalhost is alive/);
    for (const family of ['v4', 'v6'])
        assert.ok(result.output.includes('ping: sendto Network is unreachable\n' + family + '=1'));
    assert.match(result.output, /65 bytes from 127\.0\.0\.1: icmp_seq=1/);
    assert.match(result.output, /2 packets transmitted, 2 packets received, 0% packet loss/);
    assert.doesNotMatch(result.output, /unknown host|command stopped/);
    assert.ok(calls.includes(241) && calls.includes(242));
    assert.equal(calls.filter(n => n === 239).length, 5);
});

function checksum(bytes, sum = 0) {
    for (let i = 0; i < bytes.length; i += 2)
        sum += bytes[i] * 256 + (bytes[i + 1] ?? 0);
    while (sum > 65535) sum = (sum & 65535) + (sum >>> 16);
    return 65535 - sum;
}

test('ICMP mailboxes check addresses, preserve data and checksum odd-length packets', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Uint32Array(bytes.buffer, bytes.byteOffset, 1024);
    await run({vm, enter({socketCall: sock, fileCall: file, pollFiles}) {
        for (const af of [2, 26]) {
            const v6 = af === 26;
            const fd = sock(230, af, 4, v6 ? 58 : 1);
            assert.ok(fd >= 3);
            bytes.fill(0);
            bytes[0] = af;
            if (!v6) bytes[4] = 127;
            const last = v6 ? 23 : 7;
            bytes[last] = 2;
            const request = bytes.subarray(64, 75);
            request.set([v6 ? 128 : 8, 0, 0, 0, 0x12, 0x34, 0, 7, 55, 66, 77]);
            const send = () => sock(242, fd, 4160, 11, 0, 4096, 32);
            words.set([fd, 1], 20);
            assert.equal(send(), -128);
            assert.equal(pollFiles(4176, 1, 1), 0);
            bytes[last] = 1;
            if (!v6) {
                assert.equal(send(), 11); // bad checksum, no echo
                assert.equal(pollFiles(4176, 1, 1), 0);
                const check = checksum(request);
                request[2] = check >>> 8;
                request[3] = check;
            }
            assert.equal(send(), 11);
            assert.equal(send(), -11);
            assert.equal(pollFiles(4176, 1, 1), 1);
            const len = v6 ? 11 : 31;
            words.set([4352, 32, 4256, 1, 0, 0, 0], 32);
            words.set([8192, 64], 40);
            const recv = flags => sock(239, fd, 4224, 0x8000 | flags);
            assert.equal(recv(0), -14);
            words[40] = 4288;
            assert.equal(recv(2), len);
            assert.equal(recv(0), len);
            assert.equal(recv(0), -11);
            assert.equal(pollFiles(4176, 1, 1), 0);
            assert.equal(bytes[256 + last], 1);
            if (!v6) assert.equal(checksum(bytes.subarray(192, 212)), 0);
            const reply = bytes.subarray(192 + len - 11, 192 + len);
            assert.equal(reply[0], v6 ? 129 : 0);
            assert.deepEqual(reply.slice(4), request.slice(4));
            assert.equal(checksum(reply, v6 ? 2 + 11 + 58 : 0), 0);
            assert.equal(file(6, fd), 0);
        }
    }});
});

test('guest curl resolves through Wisp and waits for a delayed response', pi, async () => {
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c',
        'curl -fsS --max-time 5 http://guest.example/demo']);
    shell.mountUsr = true;
    const opened = [], closed = [];
    let request = '', response, waits = 0;
    shell.network = {
        open(id, host, port) { opened.push([id, host, port]); return 0; },
        send(id, bytes) { request += new TextDecoder().decode(bytes); return bytes.length; },
        events() { return response ? 5 : 4; },
        async wait() {
            waits++;
            response = Buffer.from('HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello');
        },
        recv(id, dst, peek) {
            if (!response) return -11;
            const n = response.copy(dst);
            if (!peek) response = response.subarray(n);
            return n;
        },
        error() { return 0; },
        close(id) { closed.push(id); }
    };
    const {result} = await run(shell);
    assert.equal(result.exitCode, 0, result.output);
    assert.equal(result.output, 'hello');
    assert.deepEqual(opened, [[1, 'guest.example', 80]]);
    assert.deepEqual(closed, [1]);
    assert.match(request, /^GET \/demo HTTP\/1.1\r\nHost: guest.example\r\n/);
    assert.ok(waits);
});

test('External TCP is opt-in and a failed copyout preserves queued bytes across dup', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    let consumed = false, closed = 0;
    const runtime = {vm, enter({socketCall: sock, fileCall: file}) {
        const offline = sock(230, 2, 2, 6);
        assert.ok(offline >= 3);
        bytes.set([2, 0, 1, 187, 192, 0, 2, 7]);
        assert.equal(sock(235, offline, 4096, 16), -128);
        assert.equal(file(6, offline), 0);
        runtime.network = {
            open(id, host, port) {
                assert.deepEqual([host, port], ['192.0.2.7', 443]);
                return 0;
            },
            recv(id, dst, peek) {
                if (consumed) return -11;
                dst[0] = 42;
                if (!peek) consumed = true;
                return 1;
            },
            close() { closed++; }
        };
        const fd = sock(230, 2, 0x100002, 6);
        assert.ok(fd >= 3);
        bytes.set([2, 0, 1, 187, 127, 0, 0, 1]);
        assert.equal(sock(235, fd, 4096, 16), -146);
        bytes.set([192, 0, 2, 7], 4);
        assert.equal(sock(235, fd, 4096, 16), 0);
        const dup = file(62, fd, 0, 12);
        assert.equal(dup, 12);
        assert.equal(file(6, fd), 0);
        assert.equal(closed, 0);
        assert.equal(sock(237, dup, 8192, 1, 0), -14);
        assert.equal(consumed, false);
        assert.equal(sock(237, dup, 4160, 1, 2), 1);
        assert.equal(runtime.networkBytes, undefined);
        assert.equal(file(3, dup, 4160, 1), 1);
        assert.equal(runtime.networkBytes, 1);
        assert.equal(bytes[64], 42);
        assert.equal(file(3, dup, 4160, 1), -11);
        assert.equal(file(6, dup), 0);
        assert.equal(closed, 1);
    }};
    await run(runtime);
});

test('a TCP burst can cross the staging buffer without losing a read edge', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Uint32Array(page.buffer, page.byteOffset, 1024);
    for (let addr = 8192; addr < 40960; addr += 4096)
        assert.ok(vm.map(BigInt(addr), 6));
    page.set([2, 0, 1, 187, 192, 0, 2, 7]);
    page.set(new TextEncoder().encode('/dev/poll\0'), 32);
    let next = 0, end = 49153;
    const network = {
        open() { return 0; },
        events() { return next < end ? 5 : 4; },
        recv(id, dst, peek) {
            if (next === end) return -11;
            const n = Math.min(end - next, dst.length);
            for (let i = 0; i < n; i++) dst[i] = (next + i) % 251;
            if (!peek) next += n;
            return n;
        },
        close() {}
    };
    await run({vm, network, enter({socketCall: sock, fileCall: file}) {
        const fd = sock(230, 2, 0x100002, 6);
        assert.equal(sock(235, fd, 4096, 16), 0);
        const poll = file(5, 4128, 2);
        assert.equal(file(54, poll, 0xd004, 0), 0);
        words.set([fd, 0x2001, 72, 0], 16);
        assert.equal(file(4, poll, 4160, 16), 16);
        words.set([4608, 1, 0], 64);
        const query = () => file(54, poll, 0xd001, 4352);
        assert.equal(query(), 1);
        assert.equal(sock(237, fd, 8192, 8192, 2), 8192);
        assert.equal(next, 0);
        assert.equal(sock(237, fd, 8192, 32768, 0), 32768);
        assert.equal(vm.load8(40959), 32767 % 251);
        assert.equal(query(), 0);
        assert.equal(file(3, fd, 8192, 32768), 16385);
        assert.equal(next, end);
        assert.equal(file(3, fd, 8192, 32768), -11);
        end += 32768;
        assert.equal(query(), 1);
        // A fault in a later chunk cannot consume it or replay the prefix.
        assert.equal(file(3, fd, 24576, 32768), 16384);
        assert.equal(end - next, 16384);
        assert.equal(file(3, fd, 8192, 32768), 16384);
        assert.equal(next, end);
        assert.equal(file(6, fd), 0);
    }});
});

test('amd64 TCP bind, accept and writev reject high pointers before narrowing', () => {
    for (const [op, ptr] of [[232, 1], [234, 1], [234, 2], [122, 1]]) {
        const vm = {ax: () => BigInt(op), arg64: i => i === ptr ? 0x100001000n : 0n};
        assert.equal(amd64Args(vm), undefined);
    }
});

test('TCP epoll wakes on fresh edges and writev preserves a partial prefix', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Uint32Array(bytes.buffer, bytes.byteOffset, 1024);
    bytes.set([2, 0, 31, 144, 127, 0, 0, 1]);
    bytes.set(new TextEncoder().encode('/dev/poll\0'), 32);
    await run({vm, enter({socketCall: sock, fileCall: file, commitExec}) {
        const listener = sock(230, 2, 2, 6), client = sock(230, 2, 2, 6);
        assert.equal(sock(232, listener, 4096, 16), 0);
        assert.equal(sock(233, listener, 1), 0);
        assert.equal(sock(235, client, 4096, 16), 0);
        const server = sock(234, listener);
        assert.ok(server > 0);
        const poll = file(5, 4128, 2);
        assert.equal(file(54, poll, 0xd004, 0), 0);
        words.set([server, 0x6005, 72, 0], 16); // ET, RDHUP, IN and OUT
        assert.equal(file(4, poll, 4160, 16), 16);
        words.set([4608, 1, 0], 64);
        const query = () => file(54, poll, 0xd001, 4352);
        assert.equal(query(), 1);
        assert.equal(words[128], 4);
        assert.equal(words[129], 72);
        assert.equal(query(), 0);
        const send = count => file(122, client, 4224, count);
        words.set([4096, 2, 4098, 2], 32);
        assert.equal(send(0), -22);
        assert.equal(send(1025), -22);
        assert.equal(send(2), 4);
        assert.equal(query(), 1);
        assert.equal(words[128], 5);
        assert.equal(query(), 0);
        assert.equal(file(3, server, 4736, 8), 4);
        assert.deepEqual(bytes.slice(640, 644), bytes.slice(0, 4));
        words[34] = 8192;
        assert.equal(send(2), 2); // second iovec faults after the first
        assert.equal(query(), 1); // drained and refilled between polls
        assert.equal(file(3, server, 4736, 8), 2);
        assert.equal(query(), 0); // no spurious writable edge
        assert.equal(sock(236, client, 1), 0);
        assert.equal(query(), 1);
        assert.equal(words[128], 0x2005);
        assert.equal(file(6, server), 0);
        assert.equal(query(), 0);
        commitExec(64);
        words.set([4096, 1, 2, 0], 32);
        assert.equal(send(1), -14);
    }});
});

test('offline TCP listener accepts a queued request, half-close and reply', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Uint32Array(bytes.buffer, bytes.byteOffset, 1024);
    await run({vm, enter({socketCall: sock, fileCall: file, pollFiles}) {
        const open = () => sock(230, 2, 0x100002, 6);
        const listener = open(), client = open(), other = open();
        const ready = fd => {
            words.set([fd, 1], 20);
            return pollFiles(4176, 1, 1);
        };
        bytes.set([2, 0, 31, 144, 192, 0, 2, 7]);
        assert.equal(sock(232, listener, 4096, 16), -126);
        bytes.set([127, 0, 0, 1], 4);
        assert.equal(sock(232, listener, 4096, 16), 0);
        assert.equal(sock(232, other, 4096, 16), -125);
        assert.equal(sock(235, client, 4096, 16), -146);
        assert.equal(sock(233, listener, 1), 0);
        assert.equal(ready(listener), 0);
        assert.equal(sock(234, listener), -11);
        assert.equal(sock(235, client, 4096, 16), 0);
        assert.equal(ready(listener), 1);
        assert.equal(sock(235, other, 4096, 16), -146); // full backlog
        bytes.set([1, 2, 3], 96);
        assert.equal(sock(240, client, 4192, 3), 3);
        assert.equal(sock(236, client, 1), 0);
        assert.equal(file(4, client, 4192, 3), -32);
        words[16] = 16;
        assert.equal(sock(234, listener, 8192, 4160), -14); // do not lose request
        const server = sock(234, listener, 4128, 4160, 0, 0x100000);
        assert.ok(server >= 3);
        assert.equal(ready(listener), 0);
        assert.equal(ready(server), 1);
        assert.equal(sock(244, client, 4144, 4160), 0);
        assert.deepEqual(bytes.slice(32, 48), bytes.slice(48, 64));
        assert.equal(sock(243, client, 4144, 4160), 0);
        assert.deepEqual(bytes.slice(0, 16), bytes.slice(48, 64));
        assert.equal(file(6, listener), 0);
        assert.equal(file(3, server, 8192, 3), -14);
        assert.equal(sock(237, server, 4224, 3, 2), 3); // MSG_PEEK
        assert.deepEqual([...bytes.slice(128, 131)], [1, 2, 3]);
        assert.equal(file(3, server, 4224, 1), 1);
        assert.equal(file(3, server, 4224, 3), 2);
        assert.deepEqual([...bytes.slice(128, 130)], [2, 3]);
        assert.equal(file(3, server, 4224, 3), 0); // EOF after SHUT_WR
        assert.equal(file(4, server, 4224, 2), 2);
        assert.equal(file(6, server), 0);
        assert.equal(file(3, client, 4192, 3), 2);
        assert.deepEqual([...bytes.slice(96, 98)], [2, 3]);
        assert.equal(file(3, client, 4192, 3), 0);
        assert.equal(file(6, client), 0);
        assert.equal(file(6, other), 0);
    }});
});

test('closing the last reference to a listener drops only unaccepted peers', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Uint32Array(bytes.buffer, bytes.byteOffset, 1024);
    const network = {open() { assert.fail('loopback reached Wisp'); }};
    await run({vm, network, enter({socketCall: sock, fileCall: file}) {
        for (let i = 0; i < 40; i++) {
            const open = () => sock(230, 2, 2, 6);
            const listener = open(), first = open(), second = open();
            bytes.set([2, 0, 0, 0, 0, 0, 0, 0]);
            assert.equal(sock(232, listener, 4096, 16), 0);
            assert.equal(sock(233, listener, 2), 0);
            words[16] = 16;
            assert.equal(sock(244, listener, 4096, 4160), 0);
            assert.ok(bytes[2] >= 192);
            bytes.set([127, 0, 0, 1], 4);
            const dup = file(62, listener, 0, 15);
            assert.equal(file(6, listener), 0);
            assert.equal(sock(235, first, 4096, 16), 0);
            assert.equal(sock(235, second, 4096, 16), 0);
            const accepted = sock(234, dup);
            assert.ok(accepted >= 3);
            assert.equal(file(6, dup), 0);
            assert.equal(file(4, first, 4096, 1), 1);
            assert.equal(file(4, second, 4096, 1), -32);
            for (const fd of [first, second, accepted]) assert.equal(file(6, fd), 0);
        }
    }});
});

test('the PI netcat server reads a request queued before accept', pi, async () => {
    let sent = false;
    const shell = guest(cpu, (event, call, args, vm) => {
        if (event !== 256 || call !== 234 || sent) return;
        // Run the client synchronously at the accept syscall boundary.
        // Use an independent scratch page to keep this deterministic.
        const {socketCall: sock, fileCall: file} = shell.kernel;
        const address = Number(vm.map(4096n, 6));
        const bytes = new Uint8Array(vm.memory.buffer, address, 4096);
        bytes.set([2, 0, 31, 144, 127, 0, 0, 1]);
        bytes.set(new TextEncoder().encode('hello\n'), 16);
        const fd = sock(230, 2, 2, 6);
        assert.ok(fd >= 3);
        assert.equal(sock(235, fd, 4096, 16), 0);
        assert.equal(file(4, fd, 4112, 6), 6);
        assert.equal(file(6, fd), 0);
        sent = true;
    }, ['/sbin/sh', '-c', 'nc -4 -d -l 127.0.0.1 8080']);
    shell.mountUsr = true;
    const {result} = await run(shell);
    assert.ok(sent, result.output);
    assert.equal(result.exitCode, 0, result.output);
    assert.equal(result.output, 'hello\n');
});

test('local TCP applies backpressure and discards unread bytes on SHUT_RD', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Uint32Array(bytes.buffer, bytes.byteOffset, 1024);
    await run({vm, enter({socketCall: sock, fileCall: file, pollFiles}) {
        const listener = sock(230, 2, 2, 6), client = sock(230, 2, 2, 6);
        bytes.set([2, 0, 31, 144, 127, 0, 0, 1]);
        assert.equal(sock(232, listener, 4096, 16), 0);
        assert.equal(sock(233, listener, 8), 0);
        assert.equal(sock(235, client, 4096, 16), 0);
        const server = sock(234, listener);
        assert.ok(server >= 3);
        for (let i = 0; i < 4; i++)
            assert.equal(file(4, client, 4096, 4096), 4096);
        assert.equal(file(4, client, 4096, 1), -11);
        words.set([client, 4], 20); // POLLOUT
        assert.equal(pollFiles(4176, 1, 1), 0);
        assert.equal(file(3, server, 4160, 1), 1);
        assert.equal(bytes[64], 2);
        assert.equal(pollFiles(4176, 1, 1), 1);
        assert.equal(file(4, client, 4096, 2), 1);
        assert.equal(sock(236, server, 0), 0);
        assert.equal(file(3, server, 4160, 1), 0);
        assert.equal(file(4, client, 4096, 1), -32);
        for (const fd of [listener, server, client]) assert.equal(file(6, fd), 0);
    }});
});

test('private HTTP preview selects one listener, bounds replies and releases its client', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const network = {open() { assert.fail('preview tried to use the relay'); }};
    await run({vm, network, enter(sys) {
        const {socketCall: sock, fileCall: file} = sys;
        function listen(lowByte) {
            const fd = sock(230, 2, 2, 6);
            bytes.set([2, 0, 31, lowByte, 127, 0, 0, 1]);
            assert.equal(sock(232, fd, 4096, 16), 0);
            assert.equal(sock(233, fd, 1), 0);
            return fd;
        }
        // More than one complete turnover of the kernel endpoint pool.
        for (let i = 0; i < 40; i++) {
            sys.previewStart(8080);
            const other = listen(145);
            assert.equal(sock(234, other), -11);
            assert.equal(sys.previewSize(), -146);
            assert.equal(file(6, other), 0);
            const listener = listen(144), server = sock(234, listener);
            assert.ok(server >= 3);
            const n = file(3, server, 4096, 4096);
            assert.equal(new TextDecoder().decode(bytes.subarray(0, n)),
                'GET / HTTP/1.0\r\nConnection: close\r\n\r\n');
            assert.equal(file(3, server, 4096, 1), 0);
            assert.equal(sock(233, listener, 1), 0);
            assert.equal(sock(234, listener), -11);
            for (let j = 0; j < 4; j++)
                assert.equal(file(4, server, 4096, 4096), 4096);
            assert.equal(sys.previewSize(), 16384);
            for (let j = 4; j < 256; j++)
                assert.equal(file(4, server, 4096, 4096), 4096);
            assert.equal(sys.previewSize(), 1048576);
            assert.equal(new Uint8Array(sys.memory.buffer, Number(sys.previewBytes()) + 1044480, 1)[0], 71);
            assert.equal(new Uint8Array(sys.memory.buffer, Number(sys.previewBytes()), 1)[0], 71);
            assert.equal(file(4, server, 4096, 1), -32);
            assert.equal(sys.previewSize(), -79);
            for (const fd of [server, listener]) assert.equal(file(6, fd), 0);
            sys.previewStart(0);
            assert.equal(sys.previewSize(), -146);
        }
    }});
});

test('GET and JSON POST use a live listener and cancellation removes only its own request', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const network = {open() { assert.fail('preview tried to use the relay'); }};
    await run({vm, network, enter(sys) {
        const {socketCall: sock, fileCall: file} = sys;
        assert.equal(sys.previewGet(0), -22);
        assert.equal(sys.previewGet(65536), -22);
        assert.equal(sys.previewGet(8080), -146);
        const listener = sock(230, 2, 2, 6);
        bytes.set([2, 0, 31, 144, 127, 0, 0, 1]);
        assert.equal(sock(232, listener, 4096, 16), 0);
        assert.equal(sock(233, listener, 2), 0);
        assert.equal(sys.blockingAccept(listener), 1);
        assert.equal(sock(234, listener), -11);
        assert.equal(sys.previewGet(8080), 0);
        const client = sock(230, 2, 2, 6);
        assert.equal(sock(235, client, 4096, 16), 0);
        sys.previewStart(0);
        const peer = sock(234, listener);
        assert.equal(file(4, client, 4096, 1), 1);
        assert.equal(file(3, peer, 4104, 1), 1);
        assert.equal(bytes[8], 2);
        for (const fd of [client, peer]) assert.equal(file(6, fd), 0);
        assert.equal(sock(234, listener), -11);

        const target = new Uint8Array(sys.memory.buffer, Number(sys.previewTarget()), 2048);
        for (const path of ['q', '//x', '/n\r\n', '/a b', '/#', '/\\']) {
            target.set(new TextEncoder().encode(path));
            assert.equal(sys.previewGet(8080, path.length), -22);
        }
        assert.equal(sys.previewGet(8080, 2049), -22);
        const path = '/vms?name=guest%201';
        target.set(new TextEncoder().encode(path));
        assert.equal(sys.previewGet(8080, path.length), 0);
        const routed = sock(234, listener);
        const got = file(3, routed, 4096, 4096);
        assert.equal(new TextDecoder().decode(bytes.subarray(0, got)),
            'GET ' + path + ' HTTP/1.0\r\nConnection: close\r\n\r\n');
        assert.equal(file(6, routed), 0);
        sys.previewStart(0);

        // POST uses the same live listener. The kernel builds the headers,
        // preserving UTF-8 bytes even when a read splits the body.
        const post = new Uint8Array(sys.memory.buffer, Number(sys.previewTarget()), 2048 + 8192);
        assert.equal(sys.previewPost(8080, 0, 1), -22);
        assert.equal(sys.previewPost(8080, path.length, 0), -22);
        assert.equal(sys.previewPost(8080, path.length, 8193), -22);
        assert.equal(sys.previewPost(8080, 2049, 1), -22);
        for (const [url, json] of [[path, '{"name":"café"}'], ['/' + 'a'.repeat(2047), '"' + 'é'.repeat(4095) + '"']]) {
            const data = new TextEncoder().encode(json);
            post.set(new TextEncoder().encode(url));
            post.set(data, url.length);
            assert.equal(sys.previewPost(8080, url.length, data.length), 0);
            assert.equal(sys.previewGet(8080), -16);
            const fd = sock(234, listener);
            const decoder = new TextDecoder();
            let actual = '', n;
            while ((n = file(3, fd, 4096, 4096)) > 0)
                actual += decoder.decode(bytes.subarray(0, n), {stream:true});
            assert.equal(n, 0);
            assert.equal(actual + decoder.decode(), 'POST ' + url + ' HTTP/1.0\r\nConnection: close\r\n' +
                'Content-Type: application/json\r\nContent-Length: ' + data.length + '\r\n\r\n' + json);
            assert.equal(file(6, fd), 0);
            sys.previewStart(0);
        }

        // Keep a single listener open for more requests than the endpoint pool.
        for (let i = 1; i <= 40; i++) {
            assert.equal(sys.previewGet(8080), 0);
            assert.equal(sys.previewGet(8080), -16);
            assert.equal(sys.previewDone(), 0);
            const fd = sock(234, listener);
            const n = file(3, fd, 4096, 4096);
            assert.equal(new TextDecoder().decode(bytes.subarray(0, n)),
                'GET / HTTP/1.0\r\nConnection: close\r\n\r\n');
            bytes[0] = i;
            assert.equal(file(4, fd, 4096, 1), 1);
            assert.equal(sys.previewDone(), 0);
            if (i % 2) {
                assert.equal(sock(236, fd, 1), 0);
                assert.equal(sys.previewDone(), 1);
            }
            assert.equal(file(6, fd), 0);
            assert.equal(sys.previewDone(), 1);
            assert.equal(sys.previewSize(), 1);
            assert.equal(new Uint8Array(sys.memory.buffer, Number(sys.previewBytes()), 1)[0], i);
            sys.previewStart(0);
        }
        assert.equal(file(6, listener), 0);
        assert.equal(sys.previewGet(8080), -146);
    }});
});
