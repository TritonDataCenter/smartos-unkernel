import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readSync, readFileSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const boot = wasm('boot'), cpu = wasm('cpu');
const pi = {skip: !process.env.PI};

async function run(runtime) {
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
        return await start(boot, 16, read, {guest: runtime});
    } finally {
        closeSync(fd);
    }
}

test('zero device fills memory, discards writes and supplies a pipeline over 1 MiB', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    page.set(new TextEncoder().encode('/dev/zero\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall, fd = file(5, 4096, 2);
        assert.ok(fd >= 3);
        page.fill(42, 128, 193);
        assert.equal(file(4, fd, 4224, 64), 64);
        assert.equal(file(3, fd, 4224, 64), 64);
        assert.deepEqual(page.slice(128, 192), new Uint8Array(64));
        assert.equal(page[192], 42);
        assert.equal(file(3, fd, 8192, 4), -14);
        assert.equal(file(6, fd), 0);
    }});
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'dd if=/dev/zero bs=32768 count=40 2>/dev/null | wc -c']);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.equal(result.output.trim(), '1310720');
    assert.deepEqual(result.failures, []);
});

test('the guest cat and wc pipeline preserves a multi-page file twice through three stages', pi, async () => {
    const path = '/usr/bin/sysinfo';
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        `/usr/bin/wc -c < ${path}; /usr/bin/cat ${path} ${path} | /usr/bin/cat | /usr/bin/wc -c`]);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.deepEqual(result.failures, []);
    const [size, piped] = result.output.trim().split(/\s+/).map(Number);
    assert.ok(size > 4096 && piped === size * 2, result.output);
});

test('three guest processes stream more than twice the pipe capacity without truncation', pi, async () => {
    const path = '/lib/libc.so.1';
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        `/usr/bin/wc -c < ${path}; /usr/bin/cat ${path} ${path} | /usr/bin/cat | /usr/bin/wc -c; ` +
        `/usr/bin/cat ${path} | /usr/bin/cmp ${path} -`]);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.ok(result.children.every(({code}) => code === 0), result.output);
    const [size, piped] = result.output.trim().split(/\s+/).map(Number);
    assert.ok(size > 1024 * 1024 && piped === size * 2, result.output);
});

test('an early reader close releases an unbounded writer and preserves the last status', pi, async () => {
    const commands = ['/usr/bin/yes | /usr/bin/head -n 2', 'print status=$?', 'exit'];
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], () => commands.shift());
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /\ny\ny\n/);
    assert.match(result.output, /\nstatus=0\n/);
    assert.equal(result.children.length, 2);
    assert.equal(result.children[0].code, 0);
    assert.notEqual(result.children[1].code, 0);
});

for (const target of ['reader', 'resumed writer']) {
    test(`interrupting a pipeline in the ${target} reclaims all children`, pi, async () => {
        const commands = ['/usr/bin/cat /lib/libc.so.1 /lib/libc.so.1 /lib/libc.so.1 | /usr/bin/cat | /usr/bin/wc -c',
            'print status=$?', 'exit'];
        let reading = false;
        const runtime = guest(cpu, (event, call, args) => {
            if (event !== 256) return;
            const pid = Number(runtime.kernel.identity(20) & 0xffffffffn);
            if (call === 3 && args[0] === 0 && pid === 4) reading = true;
            if (reading && pid === (target === 'reader' ? 4 : 2)) runtime.interrupted = true;
        }, ['/sbin/sh', '-i', '-p'], () => commands.shift());
        runtime.mountUsr = true;
        const {result} = await run(runtime);
        assert.equal(result.exitCode, 0, result.output);
        assert.deepEqual(result.failures, []);
        assert.deepEqual(result.children.map(child => child.code), [130, 130, 130]);
        assert.match(result.output, /\^C\n[\s\S]*\nstatus=130\n/);
        assert.equal(runtime.kernel.wait32(7, 0, 0, 1), -10); // P_ALL, ECHILD
    });
}

test('only the parent can resume a blocked child, and waitid respects WNOHANG', pi, async () => {
    const {vm} = guest(cpu);
    const base = 4096;
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(BigInt(base), 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(sys.yieldChild(), 0);
        assert.equal(sys.wait32(0, 2, base, 1), -11); // wake the child
        page.fill(255);
        assert.equal(sys.wait32(0, 2, base, 1 | 64), 0);
        assert.equal(page[0], 0);
        assert.equal(sys.fork32(0, 0), 3);
        assert.equal(sys.resumeChild(2), -10);
        sys.finishChild(3);
        assert.equal(sys.wait32(0, 3, base, 1), 0);
        assert.equal(sys.resumeChild(2), 0);
        sys.finishChild(2);
        assert.equal(sys.wait32(0, 2, base, 1), 0);
        assert.equal(sys.resumeChild(2), -10);
    }});
});

test('pipe preserves bytes across wrap, atomic writes, copy faults and final close', pi, async () => {
    const {vm} = guest(cpu);
    const base = 4096;
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(BigInt(base), 6)), 4096);
    vm.map(8192n, 6);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    await run({vm, enter({fileCall: file, pollFiles: poll, blockingPipe}) {
        assert.equal(file(42, base, 0), 0);
        const a = data.getUint32(0, true), b = data.getUint32(4, true);
        assert.equal(blockingPipe(a), 1);
        assert.equal(file(62, a, 4, 0x80), 0); // F_SETFL, O_NONBLOCK
        assert.equal(blockingPipe(a), 0);
        assert.equal(file(62, a, 4, 4), 0); // O_NDELAY
        assert.equal(blockingPipe(a), 0);
        assert.equal(file(62, a, 4, 0), 0);
        assert.equal(blockingPipe(a), 1);
        assert.equal(file(118, a, 6), 5120); // fpathconf(_PC_PIPE_BUF)
        const writable = () => {
            data.setInt32(0, a, true);
            data.setInt16(4, 4, true); // POLLOUT
            return poll(base, 1, 1);
        };
        assert.equal(writable(), 1);
        // The first half fits in guest memory, but neither half should commit.
        page.fill(0xaa);
        for (let i = 0; i < 4; i++) assert.equal(file(4, a, base, 4094), 4094);
        assert.equal(file(4, a, 12288 - 8, 16), -14);
        page.fill(0xbb);
        assert.equal(file(4, a, base, 16), 16);
        for (let i = 0; i < 4; i++) assert.equal(file(3, b, base, 4094), 4094);
        assert.equal(file(3, b, 12288 - 8, 16), -14);
        assert.equal(file(3, b, base, 16), 16);
        assert.ok(page.slice(0, 16).every(byte => byte === 0xbb));

        for (let i = 0; i < 256; i++) {
            page.fill(i);
            assert.equal(file(4, a, base, 4096), 4096);
        }
        assert.equal(writable(), 0);
        assert.equal(file(4, a, base, 1), -11);
        assert.equal(file(3, b, base, 4096), 4096);
        assert.ok(page.every(byte => byte === 0));
        assert.equal(writable(), 1);
        page.fill(0xab);
        assert.equal(file(4, a, base, 5120), -11); // illumos PIPE_BUF
        assert.equal(file(4, a, base, 5121), 4096);
        assert.equal(file(6, a), 0);
        for (let i = 1; i <= 256; i++) {
            assert.equal(file(3, b, base, 4096), 4096);
            assert.ok(page.every(byte => byte === (i === 256 ? 0xab : i)));
        }
        assert.equal(file(3, b, base, 1), 0);
        assert.equal(file(6, b), 0);
        assert.equal(file(42, base, 0), 0);
        assert.equal(file(3, data.getUint32(4, true), base, 1), -11);
    }});
});

test('mkfifo creates a shared volatile queue usable from the amd64 shell', pi, async () => {
    const lines = ['mkfifo /tmp/q && ls -l /tmp/q',
        'exec 4<>/tmp/q; print -u4 hello; read -u4 word; print received=$word',
        'exec 4>&-; rm /tmp/q', 'exit'];
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], () => lines.shift());
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /\nprw-r--r--\s+1 root.*\/tmp\/q\n/);
    assert.match(result.output, /\nreceived=hello\n/);
});

test('mknodat, named FIFO peer lifetime, poll, unlink and reuse', pi, async () => {
    const {vm} = guest(cpu);
    const path = 4096;
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const name = value => page.set(new TextEncoder().encode(value + '\0'));
    await run({vm, enter({fileCall: file, pollFiles: poll}) {
        name('/etc/cron.d/not-cron');
        assert.equal(file(14, path, 0o10600), -30);
        name('/tmp/q');
        assert.equal(file(14, path, 0o20600), -48);
        for (let i = 0; i < 20; i++) {
            assert.equal(file(48, 0xffd19553, path, 0o10600), 0);
            assert.equal(file(14, path, 0o10600), -17);
            assert.equal(file(5, path, 0x81), -6); // ENXIO
            assert.equal(file(5, path, 0), -11); // waiting for writer
            const reader = file(5, path, 0x80);
            assert.ok(reader >= 3);
            assert.equal(file(3, reader, 5000, 1), 0);
            const writer = file(5, path, 1);
            assert.ok(writer > reader);
            assert.equal(file(62, writer, 4, 0x80), 0); // F_SETFL
            assert.equal(file(3, writer, 5000, 1), -9);
            assert.equal(file(3, reader, 5000, 1), -11);
            data.setInt32(128, reader, true);
            data.setUint16(132, 1, true);
            assert.equal(poll(path + 128, 1, 1), 0);
            assert.equal(file(4, writer, path, 6), 6);
            assert.equal(poll(path + 128, 1, 1), 1);
            assert.equal(file(10, path), 0);
            assert.equal(file(14, path, 0o10600), 0);
            const other = file(5, path, 2);
            assert.equal(file(3, other, 5000, 1), -11);
            assert.equal(file(3, reader, 5000, 6), 6);
            assert.deepEqual(page.slice(904, 910), page.slice(0, 6));
            assert.equal(file(6, reader), 0);
            assert.equal(file(4, writer, path, 1), -32);
            assert.equal(file(6, writer), 0);
            assert.equal(file(6, other), 0);
            assert.equal(file(10, path), 0);
        }
    }});
});

test('the cron daemon wakes on each FIFO refresh and reopens the root crontab', pi, async () => {
    // illumos cron.h struct message, etype REFRESH and 65 unused bytes.
    const refresh = "printf 'r%65s' '' >/etc/cron.d/FIFO";
    const lines = ['export SMF_FMRI=svc:/system/cron:default; /lib/svc/method/svc-cron',
        'ls -l /etc/cron.d/FIFO /var/cron/log', refresh, refresh, 'cat /var/cron/log', 'exit'];
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], () => lines.shift());
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.limit, undefined);
    assert.deepEqual(result.failures, []);
    assert.equal(result.exitCode, 0);
    assert.equal(result.opens.filter(o => o.path === '/etc/cron.d/crontabs/root' && o.result >= 0).length, 3);
    assert.match(result.output, /prw-------\s+1 root.*\/etc\/cron.d\/FIFO/);
    assert.match(result.output, /-rw-------\s+1 root.*\/var\/cron\/log/);
    const log = result.output.match(/\*\*\* cron started \*\*\*\s+pid = (\d+)/);
    assert.ok(log, result.output);
    assert.deepEqual(result.waiters, [Number(log[1])]);
    assert.equal(result.output.match(/re-scheduling jobs/g)?.length, 2);
});

test('masked FIFO polling restores the original mask on timeout and readiness', pi, async () => {
    const {vm} = guest(cpu);
    const addr = 4096;
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const poll = addr + 128, mask = addr + 256;
    page.set(new TextEncoder().encode('/tmp/daemon\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        assert.equal(file(14, addr, 0o10600), 0);
        const fd = file(5, addr, 2);
        assert.ok(fd >= 3);
        data.setInt32(128, fd, true);
        data.setInt16(132, 1, true); // POLLIN
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(sys.processInfo(39, 3), 2); // setsid
        assert.equal(sys.lwpMask(3, 2, 0, 0, 0), 0n);
        assert.equal(sys.parkFifo(poll, 8192, 0), -14);
        assert.equal(sys.parkFifo(poll, mask, 1), 0); // zero timeout
        assert.equal(sys.parkFifo(poll, mask, 0), -11);
        assert.equal(sys.identity(20), 1n);
        assert.equal(sys.fifoReady(2), 0);
        assert.equal(sys.resumeFifo(2, poll), 0); // timer expired
        assert.equal(sys.lwpMask(3, 2, 0, 0, 0), 2n);
        assert.equal(sys.parkFifo(poll, mask, 0), -11);
        assert.equal(file(4, fd, addr, 1), 1);
        assert.equal(sys.fifoReady(2), 1);
        assert.equal(sys.resumeFifo(2, poll), 1);
        assert.equal(data.getInt16(134, true), 1);
        assert.equal(sys.lwpMask(3, 0, 0, 0, 0), 2n);

        // Pending SIGCLD interrupts poll only if its temporary mask permits it.
        data.setUint32(324, 0x1234, true);
        assert.equal(sys.signalCall(98, 18, addr + 320, 0), 0);
        assert.equal(sys.fork32(0, 0), 3);
        sys.finishChild(0);
        assert.equal(sys.parkFifo(poll, mask, 1), -4);
        data.setUint32(256, 1 << 17, true);
        assert.equal(sys.parkFifo(poll, mask, 1), 1);
        sys.finishChild(-1);
        assert.equal(sys.fifoReady(2), 0);
        assert.equal(file(6, fd), 0);
    }});
});
