import {readFileSync} from 'node:fs';
import {start, formatBoot} from './start.mjs';

const module = new WebAssembly.Module(readFileSync('build/boot.wasm'));
console.log(formatBoot(start(module)));
