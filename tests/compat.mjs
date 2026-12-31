import test from 'node:test';
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {nativeSupport, compatMaxMiB} from '../boot/continuations.mjs';

const boot = new WebAssembly.Module(readFileSync('build/boot32.wasm'));

test('select native modules only with JSPI and both 64-bit address types', () => {
    const enabled = {Suspending() {}, promising() {}, validate: WebAssembly.validate};
    assert.equal(nativeSupport(enabled), true);
    for (const missing of [{Suspending: undefined}, {promising: undefined}, {validate: () => false}])
        assert.equal(nativeSupport({...enabled, ...missing}), false);
});

test('compatibility boot preserves thread state across repeated asynchronous waits', async () => {
    const run = async mib => {
        let ms = 0;
        const clock = {now: () => ms, async idle() { ms += 5; }};
        const {events} = await start(boot, mib, undefined, {clock});
        assert.deepEqual(events[2], [3, mib * 256, mib * 1048576]);
        assert.equal(ms, 10);
        assert.deepEqual(events.at(-1), [9, 6, 0]);
    };
    await Promise.all([run(128), run(compatMaxMiB)]);
    await assert.rejects(start(boot, 4096), /2 GiB/);
    await assert.rejects(start(boot, 16, () => { throw Error('disk offline'); }), /disk offline/);
});

test('lowered CPU still accepts 64-bit guest addresses', () => {
    const module = new WebAssembly.Module(readFileSync('build/cpu32.wasm'));
    const vm = new WebAssembly.Instance(module).exports;
    const high = vm.map(0x100001000n, 6);
    const low = vm.map(4096n, 6);
    assert.ok(high && low);
    assert.notEqual(high, low);
});
