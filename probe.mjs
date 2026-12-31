import {openAsBlob, readFileSync} from 'node:fs';
import {probe, describe} from './exec.mjs';

const module = new WebAssembly.Module(readFileSync('build/cpu.wasm'));
const kernel = new WebAssembly.Module(readFileSync('build/kernel.wasm'));
const result = await probe(module, await openAsBlob(process.argv[2]), kernel);
console.log(describe(result));
if (result.event === 256)
    console.log('Stack words', result.args.map(n => '0x' + n.toString(16)).join(' '));
if (result.event !== 256 || result.eax !== 209) process.exitCode = 1;
