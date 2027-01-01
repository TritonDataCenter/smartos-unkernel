import {Worker} from 'node:worker_threads';
import {openSync, readSync, readFileSync, closeSync} from 'node:fs';
import test from 'node:test';
import assert from 'node:assert/strict';
import {parallelFactory} from '../boot/smp.mjs';
import {guest} from '../exec.mjs';
import {start} from '../boot/start.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const module = wasm('cpu-smp');
async function pair(t) {
    const worker = new Worker(new URL('data:text/javascript,' + encodeURIComponent(`
        import {parentPort} from 'node:worker_threads';
        import {peerHandler} from '${new URL('../boot/peer.mjs', import.meta.url)}';
        parentPort.on('message', peerHandler());
        parentPort.postMessage('ready');
    `)));
    t.after(() => worker.terminate());
    await new Promise((resolve, reject) => worker.once('message', resolve).once('error', reject));
    return parallelFactory(module, worker);
}

test('two real x86 CPUs cross a shared barrier in one quantum and preserve locked increments', async t => {
    const {create, stats} = await pair(t);
    const vm = create();
    const addr = Number(vm.map(4096n, 5));
    const data = Number(vm.map(8192n, 6));
    // rbx = 8192. Arrive, spin until both CPUs have arrived, then add
    // 100000 to the same word per CPU. Serial execution runs out of budget.
    new Uint8Array(vm.memory.buffer, addr, 28).set([
        0xbb, 0, 0x20, 0, 0, 0xf0, 0xff, 3,
        0x83, 0x3b, 2, 0x75, 0xfb,
        0xb9, 0xa0, 0x86, 1, 0,
        0xf0, 0xff, 0x43, 4, 0xff, 0xc9, 0x75, 0xf8, 15, 5
    ]);
    assert.equal(vm.start(4096n, 10000n, 64), 1);
    const regs = new BigUint64Array(vm.memory.buffer, Number(vm.lwpContext64()), 28);
    regs[17] = 4096n;
    regs[20] = 11000n;
    vm.initLwp64(2);
    const sys = {identity: () => 1, readyPeer: () => 2};
    assert.equal(vm.runPair(sys, 10000000), 256);
    assert.deepEqual([...new Uint32Array(vm.memory.buffer, data, 2)], [2, 200000]);
    assert.ok(stats.instructions >= 300000n);
    vm.switchLwp(1, 2);
    assert.equal(vm.runPair({identity: () => 2}, 1), 256);
    assert.equal(vm.reg32(17), 11000);
    assert.equal(vm.pc(), 4124n);
    assert.equal(stats.quanta, 1);
});

test('stock zpool import uses both workers and returns to the shell', {skip: !process.env.PI}, async t => {
    const {create, stats} = await pair(t);
    const runtime = guest(create, undefined, ['/sbin/sh', '-c',
        'zpool import -d /dev/dsk zones; print status=$?; uname -s']);
    runtime.mountUsr = true;
    const offsets = [];
    runtime.disk = {
        size: 2 ** 32,
        async read(off, [bytes]) { offsets.push(off); bytes.fill(0); },
        async write() { assert.fail('unexpected write'); },
        async flush() {}
    };
    const fd = openSync(process.env.PI, 'r');
    t.after(() => closeSync(fd));
    const read = (off, dst) => readSync(fd, dst, 0, dst.length, off);
    const {result} = await start(wasm('boot'), 128, read, {guest: runtime});
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /no such pool available\nstatus=1\nSunOS/);
    assert.equal(offsets.length, 16);
    assert.ok(stats.quanta > 0 && stats.instructions > 0n);
});
