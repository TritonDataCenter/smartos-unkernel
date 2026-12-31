import {openAsBlob, readFileSync} from 'node:fs';
import test from 'node:test';
import assert from 'node:assert/strict';
import {openArchive} from '../archive.mjs';
import {load, probe, describe} from '../exec.mjs';

test('reject truncated archives and wrong filesystem', async () => {
    await assert.rejects(openArchive(new Blob()), /outside boot archive/);
    await assert.rejects(openArchive(new Blob([new Uint8Array(10240)])), /UFS1/);
});

test('reject foreign ELF before mapping', () => {
    const elf = new Uint8Array(52);
    elf.set([127, 69, 76, 70, 2, 1]);
    assert.throws(() => load(null, elf, 0), /i386/);
});

test('PI linker returns from realtime and reaches systeminfo', {skip: !process.env.PI}, async () => {
    const wasm = new WebAssembly.Module(readFileSync('build/cpu.wasm'));
    const result = await probe(wasm, await openAsBlob(process.env.PI));
    assert.equal(result.clocks, 1);
    assert.equal(result.event, 256);
    assert.equal(result.eax, 139);
    assert.ok(result.instructions > 0);
    assert.match(describe(result), /systeminfo/);
});
