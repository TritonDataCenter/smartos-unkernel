// Opt-in, local image only. Time each command from submission to the next
// prompt. Run each build in a new Node process to include cold compilation.
import assert from 'node:assert/strict';
import {closeSync, openSync, readFileSync, readSync} from 'node:fs';
import {cpuFactory} from '../build/site/boot/jit.mjs';
import {cachedDisk, start} from '../build/site/boot/start.mjs';
import {guest} from '../build/site/exec.mjs';

const touched = process.env.TRACE_BLOCKS && new Set();
const commands = touched ? [['uname -s', /SunOS/], ['ls -la', /usr\.lgz/]] : [
    ['uname -s', /\nSunOS\n/],
    ['ls -l /', /bin -> usr\/bin/],
    ['ls -l /', /bin -> usr\/bin/],
    ['ls -la /usr/bin >/dev/null', /dev\/null\nsmartos# /],
    ['/usr/node/bin/node -e "console.log(42)"', /\n42\n/],
    ['imgadm --version', /\nimgadm [0-9]/]
];

if (!process.env.PI) throw Error('Set PI to an unpacked SmartOS boot archive');
const jit = process.env.JIT !== '0';
const module = name => new WebAssembly.Module(readFileSync('build/site/' + name + '.wasm'));
let last = performance.now(), printed = 0;
let [line, expected] = ['first prompt', /smartos# /];
const create = await cpuFactory(jit, module);
const runtime = guest(create, undefined, ['/sbin/sh', '-i', '-p'], output => {
    const ms = Math.round(performance.now() - last);
    assert.match(output.slice(printed), expected);
    if (touched) console.log('Touched', touched.size, 'blocks', [...touched].sort((a,b) => a-b).join(','));
    console.log(ms, 'ms', line);
    printed = output.length;
    if (!commands.length) return 'exit';
    [line, expected] = commands.shift();
    last = performance.now();
    return line;
});
assert.equal(Boolean(runtime.vm.jit), jit);
runtime.mountUsr = true;
const image = openSync(process.env.PI, 'r');
try {
    const read = cachedDisk((offset, size) => {
        if (touched) touched.add(offset / size);
        const bytes = Buffer.alloc(size);
        return bytes.subarray(0, readSync(image, bytes, 0, size, offset));
    });
    const {result} = await start(module('boot'), 128, read, {guest: runtime});
    assert.equal(result.exitCode, 0);
    assert.equal(result.failures.length, 0);
    assert.equal(commands.length, 0);
} finally {
    closeSync(image);
}
