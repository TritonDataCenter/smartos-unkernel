import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readFileSync, readSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';

const pi = {skip: !process.env.PI};
const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));

async function run(enter) {
    const {vm} = guest(wasm('cpu'));
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset + 256, 3840);
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
        await start(wasm('boot'), 16, read, {guest: {vm, enter(sys) {
            const file = sys.fileCall;
            function open(name, flags = 0) {
                page.set(new TextEncoder().encode(name + '\0'));
                return file(5, 4096, flags);
            }
            function record(name) {
                const fd = open(name);
                assert.ok(fd >= 3, name);
                const n = file(3, fd, 4352, data.byteLength);
                assert.ok(n > 0, name);
                assert.equal(file(3, fd, 4352, 4), 0);
                assert.equal(file(6, fd), 0);
                return n;
            }
            const string = off => new TextDecoder().decode(page.subarray(
                256 + off, page.indexOf(0, 256 + off)));
            enter({sys, file, open, record, string, data});
        }}});
    } finally {
        closeSync(fd);
    }
}

test('kwemu counts user pages independently of page tables and recycled frames', () => {
    const vm = new WebAssembly.Instance(wasm('cpu')).exports;
    assert.equal(vm.mappedPages(), 0);
    assert.ok(vm.map(4096n, 6));
    assert.equal(vm.map(4096n, 6), 0n);
    assert.ok(vm.map(0xc0000000n, 6));
    assert.equal(vm.mappedPages(), 2);
    assert.equal(vm.unmap32(4096, 8192), 0);
    assert.equal(vm.mappedPages(), 1);
    assert.ok(vm.map(8192n, 6));
    assert.equal(vm.mappedPages(), 2);
});

test('/proc lists live slots and preserves descriptor identity after wait', pi, async () => {
    await run(({sys, file, open, record, string, data}) => {
        function pids() {
            const rows = new DataView(sys.memory.buffer, Number(sys.processSnapshot()));
            const ids = [];
            for (let i = 0; rows.getUint32(i, true); i += 40)
                ids.push(rows.getUint32(i, true));
            return ids;
        }
        assert.deepEqual(pids(), [1]);
        assert.equal(open('/proc/12abc'), -2);
        assert.equal(open('/proc/999999999999999999'), -2);
        assert.equal(open('/proc/1/psinfo', 1), -30);
        const pid = sys.fork32(0, 0);
        assert.equal(pid, 2);
        assert.deepEqual(pids(), [1, 2]);
        const dir = open('/proc/.');
        assert.equal(file(213, dir, 4352, 8), -22);
        for (const expected of ['.', '..', '1', '2']) {
            assert.equal(file(213, dir, 4352, 24), 24);
            assert.equal(string(18), expected);
        }
        assert.equal(file(213, dir, 4352, 24), 0);
        assert.equal(file(6, dir), 0);
        assert.equal(record('/proc/self/psinfo'), 336);
        assert.equal(data.getUint32(8, true), 2);
        assert.equal(data.getUint32(12, true), 1);
        sys.finishChild(0);
        assert.equal(record('/proc/2/./psinfo'), 336);
        assert.equal(data.getUint32(4, true), 0); // zombie
        assert.deepEqual(pids(), [1, 2]);
        const fd = open('/proc/2/psinfo');
        assert.equal(sys.wait32(0, 2, 4352, 1), 0);
        assert.deepEqual(pids(), [1]);
        assert.equal(open('/proc/2/psinfo'), -2);
        assert.equal(sys.fork32(0, 0), 3);
        assert.equal(file(3, fd, 4352, 336), -2);
        sys.finishChild(-1);
        assert.equal(file(6, fd), 0);
    });
});

test('procfs uses the reader ABI and retains the subject’s exec vector', pi, async () => {
    await run(({sys, file, open, record, string, data}) => {
        const args = new Uint8Array(sys.memory.buffer, Number(sys.procArgs()), 80);
        args.set(new TextEncoder().encode('/sbin/init -s'));
        sys.procAux(0, 2014, 0xdfffff80);
        sys.userTime(1500000000n);
        sys.procPages(35);
        assert.equal(record('/proc/self/psinfo'), 336);
        assert.equal(data.getUint32(56, true), 1);
        assert.equal(data.getUint32(72, true), 1);
        assert.equal(data.getUint32(76, true), 500000000);
        assert.equal(string(88), 'init');
        assert.equal(string(104), '/sbin/init -s');
        assert.equal(data.getUint8(200), 1);
        assert.ok(record('/proc/self/auxv') >= 16);
        assert.equal(data.getUint32(0, true), 2014);
        assert.equal(data.getUint32(4, true), 0xdfffff80);
        assert.equal(sys.fork32(0, 0), 2);
        sys.commitExec(64);
        sys.procArgs();
        assert.equal(record('/proc/self/psinfo'), 416);
        assert.equal(data.getUint8(256), 2);
        assert.equal(record('/proc/1/psinfo'), 416);
        assert.equal(data.getUint8(256), 1);
        assert.equal(string(152), '/sbin/init -s');
        assert.equal(data.getBigUint64(48, true), 140n);
        assert.equal(data.getBigUint64(56, true), 140n);
        assert.equal(data.getBigInt64(104, true), 1n);
        assert.equal(record('/proc/1/status'), 1680);
        assert.equal(data.getUint32(8, true), 1);
        assert.ok(record('/proc/1/sigact') >= 96);
        const fd = open('/proc/1/auxv');
        assert.equal(file(3, fd, 4352, 8), 8);
        assert.equal(data.getBigUint64(0, true), 2014n);
        assert.equal(file(3, fd, 4352, 8), 8);
        assert.equal(data.getBigUint64(0, true), 0xdfffff80n);
        assert.equal(file(6, fd), 0);
        sys.finishChild(-1);
    });
});

test('the mounted PI runs ps, ps -ef and one prstat zone sample', pi, async () => {
    const runtime = guest(wasm('cpu'), undefined, ['/sbin/sh', '-c',
        'ps; ps -ef; prstat -c -Z 1 1']);
    runtime.mountUsr = true;
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
        const {result} = await start(wasm('boot'), 128, read, {guest: runtime});
        assert.equal(result.exitCode, 0, result.output);
        assert.deepEqual(result.failures, []);
        assert.match(result.output, /\b2\s+\S+\s+\d+:\d+\s+ps\s/);
        assert.match(result.output, /root\s+3\s+1\s+.*\bps -ef/);
        assert.match(result.output, /\b4\s+root\s+[1-9]\d*K\s+[1-9]\d*K.*prstat\/1/);
        assert.match(result.output, /ZONEID[\s\S]+\bglobal\b/);
    } finally {
        closeSync(fd);
    }
});
