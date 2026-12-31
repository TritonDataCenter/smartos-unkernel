import {openAsBlob, readFileSync} from 'node:fs';
import {probe, describe} from './exec.mjs';

const module = new WebAssembly.Module(readFileSync('build/cpu.wasm'));
const result = await probe(module, await openAsBlob(process.argv[2]));
console.log(describe(result));
if (result.event !== 256) process.exitCode = 1;
