import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readFileSync, readSync} from 'node:fs';
import {guest} from '../exec.mjs';
import {start} from '../boot/start.mjs';
import {stageFiles, validateFiles, exportFile} from '../boot/stage.mjs';

const file = name => new File([], name);

test('validate the entire batch before touching the guest', async () => {
    await stageFiles(null, null, [], 128);
    validateFiles(Array.from({length: 8}, (_, i) => file(i + '.a_b-c')), 128);
    validateFiles([file('a'.repeat(100))], 128);
    for (const name of ['', '.', '..', '../x', '/x', 'a/b', 'a\\b', 'foo\0', 'a\n',
        '.hidden', '_name', '-a', 'a b', 'é', 'a'.repeat(101)])
        assert.throws(() => validateFiles([file(name)], 128), /File names/);
    for (const files of [null, {}, [null], [new Blob()], [{name: 'x', size: 1}]])
        assert.throws(() => validateFiles(files, 128));
    assert.throws(() => validateFiles(Array(9).fill(file('a')), 128), /8 files/);
    assert.throws(() => validateFiles([file('a')], NaN), /heap/);
    await assert.rejects(stageFiles(null, null, [file('x'), file('x')], 128), /Duplicate/);
});

test('limit total size to half the heap and never more than 512 MiB', () => {
    // Exercise the boundaries without allocating half a gigabyte.
    const sized = (name, size) => Object.defineProperty(file(name), 'size', {value: size});
    for (const [heap, cap] of [[128, 64], [512, 256], [8192, 512]]) {
        const first = sized('a', cap * 1024 * 1024 - 1);
        validateFiles([first, sized('b', 1)], heap);
        assert.throws(() => validateFiles([first, sized('b', 2)], heap), new RegExp(cap + ' MiB'));
    }
});

test('release scratch space and remove a partial file on short writes', async () => {
    const input = [new File(['abc'], 'partial')];
    await assert.rejects(stageFiles({map: () => 0n}, null, input, 128), /guest page/);
    const calls = [];
    const vm = {
        memory: {buffer: new ArrayBuffer(8192)},
        map: () => 4096n,
        unmap32(addr, size) { calls.push([addr, size]); }
    };
    const sys = {fileCall(op, ...args) {
        calls.push([op, ...args]);
        return op === 5 ? 3 : op === 4 ? 2 : 0;
    }};
    await assert.rejects(stageFiles(vm, sys, input, 128), /Could not write/);
    assert.deepEqual(calls, [[5, 4096, 0x501, 0o600], [4, 3, 4096, 3], [6, 3], [10, 4096], [4096, 4096]]);
});

for (const suffix of ['', '32']) {
    test('stage binary and empty files before shell startup on wasm' + (suffix || '64'),
        {skip: !process.env.PI}, async t => {
        const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + suffix + '.wasm'));
        const runtime = guest(wasm('cpu'), undefined, ['/sbin/sh', '-c', 'wc -c </var/tmp/data.bin']);
        runtime.mountUsr = true;
        const {vm, enter} = runtime;
        const bytes = Uint8Array.from({length: 512 * 1024 + 31}, (_, i) => (i * 31 + (i >>> 12)) & 255);
        const slices = [];
        class Input extends File {
            slice(start, end) {
                slices.push([start, end]);
                return super.slice(start, end);
            }
            arrayBuffer() { throw Error('whole file read'); }
        }
        runtime.enter = async (sys, ...args) => {
            const data = new Input([bytes], 'data.bin');
            await stageFiles(vm, sys, [data, file('empty')], 16);
            assert.throws(() => exportFile(sys, '../etc/passwd'), /File names/);
            assert.throws(() => exportFile(sys, 'missing'), /not found/);
            assert.equal(exportFile(sys, 'empty').size, 0);
            const copy = exportFile(sys, 'data.bin');
            assert.deepEqual(new Uint8Array(await copy.arrayBuffer()), bytes);
            assert.deepEqual(slices, [[0, 262144], [262144, 524288], [524288, bytes.length]]);
            assert.equal(vm.load8(4096), -1);
            await assert.rejects(stageFiles(vm, sys, [file('earlier'), file('data.bin')], 16), /already exists/);
            const broken = new File(['x'], 'broken');
            broken.slice = () => new Blob();
            await assert.rejects(stageFiles(vm, sys, [broken], 16), /Incomplete read/);
            assert.equal(vm.load8(4096), -1);

            const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
            function open(name) {
                page.set(Buffer.from('/var/tmp/' + name + '\0'));
                return sys.fileCall(5, 4096, 0);
            }
            for (const name of ['earlier', 'broken']) assert.equal(open(name), -2);
            const fd = open('empty');
            assert.ok(fd >= 3);
            assert.equal(sys.fileCall(3, fd, 4096, page.length), 0);
            assert.equal(sys.fileCall(6, fd), 0);
            const source = open('data.bin');
            assert.equal(source, fd);
            for (let off = 0; off < bytes.length; off += page.length) {
                const expected = bytes.subarray(off, off + page.length);
                assert.equal(sys.fileCall(3, source, 4096, page.length), expected.length);
                assert.deepEqual(page.subarray(0, expected.length), expected);
            }
            assert.equal(sys.fileCall(3, source, 4096, page.length), 0);
            assert.equal(sys.fileCall(6, source), 0);
            vm.unmap32(4096, page.length);
            return enter(sys, ...args);
        };
        const image = openSync(process.env.PI, 'r');
        t.after(() => closeSync(image));
        const {result} = await start(wasm('boot'), 16,
            (off, dst) => readSync(image, dst, 0, dst.length, off), {guest: runtime});
        assert.equal(result.exitCode, 0, result.output);
        assert.equal(result.output.trim(), String(bytes.length));
    });
}
