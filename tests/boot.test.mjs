import test from 'node:test';
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import {start, formatBoot} from '../boot/start.mjs';

const module = new WebAssembly.Module(readFileSync('build/boot.wasm'));

test('early startup has no host services beyond reporting and halt', () => {
    const imports = WebAssembly.Module.imports(module).map(x => x.module + '.' + x.name);
    assert.deepEqual(imports.sort(), ['host.report', 'host.stop']);
});

test('fresh instances run main and initialize independent kernel heaps', () => {
    for (const mib of [4, 16, 32, 4]) {
        const events = start(module, mib);
        assert.deepEqual(events.slice(0, 3), [[1, 0, 1], [2, 0, 1], [3, mib * 256, mib * 1048576]]);
        assert.equal(events.length, 5);
        assert.equal(events[3][0], 4);
        assert.equal(events[3][1], 66);
        assert.ok(events[3][2] > 0 && events[3][2] < mib * 1048576);
        assert.deepEqual(events[4], [5, 110, 0]);
        assert.match(formatBoot(events), /illumos main → startup/);
    }
});

test('a bad heap request cannot report a successful halt', () => {
    for (const size of [0, 3, 129, 4.5]) assert.throws(() => start(module, size), RangeError);
    const {exports: kernel} = new WebAssembly.Instance(module, {host: {
        report() {}, stop() { assert.fail('unexpected halt'); }
    }});
    assert.throws(() => kernel.boot(0), WebAssembly.RuntimeError);
    assert.throws(() => kernel.boot(16), WebAssembly.RuntimeError);
});
