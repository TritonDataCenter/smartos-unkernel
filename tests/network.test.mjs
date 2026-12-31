import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readSync, readFileSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';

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

test('TCP is opt-in and a failed copyout preserves queued bytes across dup', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    let consumed = false, closed = 0;
    const runtime = {vm, enter({socketCall: sock, fileCall: file}) {
        assert.equal(sock(230, 2, 2, 6), -120);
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
        assert.equal(sock(235, fd, 4096, 16), -128);
        bytes.set([192, 0, 2, 7], 4);
        assert.equal(sock(235, fd, 4096, 16), 0);
        const dup = file(62, fd, 0, 12);
        assert.equal(dup, 12);
        assert.equal(file(6, fd), 0);
        assert.equal(closed, 0);
        assert.equal(sock(237, dup, 8192, 1, 0), -14);
        assert.equal(consumed, false);
        assert.equal(file(3, dup, 4160, 1), 1);
        assert.equal(bytes[64], 42);
        assert.equal(file(3, dup, 4160, 1), -11);
        assert.equal(file(6, dup), 0);
        assert.equal(closed, 1);
    }};
    await run(runtime);
});
