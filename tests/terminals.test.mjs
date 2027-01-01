import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openSync, readSync, readFileSync} from 'node:fs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const boot = wasm('boot'), cpu = wasm('cpu');
const pi = {skip: !process.env.PI};

async function run(runtime, clock) {
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
        return await start(boot, 128, read, {guest: runtime, clock});
    } finally {
        closeSync(fd);
    }
}

function port() {
    let prompt = Promise.withResolvers(), input;
    return {
        ready: () => prompt.promise,
        readLine(text) {
            input = Promise.withResolvers();
            prompt.resolve(text);
            return input.promise;
        },
        send(line) {
            prompt = Promise.withResolvers();
            input.resolve(line);
            return prompt.promise;
        },
        cancel() { input?.resolve(null); }
    };
}

function startConsole() {
    const root = port();
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], root.readLine);
    runtime.mountUsr = runtime.multi = true;
    return {root, runtime, done: run(runtime)};
}

test('concurrent sessions keep separate TTYs and share the process and file namespaces', pi, async () => {
    const {root, runtime, done} = startConsole();
    await root.ready();
    await root.send('x=alpha; print shared >/tmp/root-file');
    const peer = port();
    const second = runtime.terminals.open(1, peer);
    await peer.ready();
    assert.equal(await runtime.terminals.inspect(1, sys => sys.resizeTerminal(1, 37, 120)), 0);
    const transcript = await peer.send('x=beta; cd /tmp; print "$x $$"; cat root-file; tty; stty -a; who; print done >result');
    assert.match(transcript, /\nbeta \d+\nshared\n\/dev\/pts\/1\n/);
    assert.match(transcript, /rows = 37; columns = 120/);
    assert.match(transcript, /root\s+console[\s\S]*root\s+pts\/1/);
    const primary = await root.send('print "$x $$"; pwd; cat /tmp/result; stty -a; wait; print waited');
    assert.match(primary, /\nalpha 1\n\/\ndone\n/);
    assert.match(primary, /rows = 24; columns = 80/);
    assert.match(primary, /\nwaited\n/);
    assert.doesNotMatch(primary, /beta/);
    peer.send('exit 17');
    assert.equal((await second).exitCode, 17);
    const after = await root.send('who; ps -ef');
    assert.doesNotMatch(after, /pts\/1/);
    root.send('exit');
    assert.equal((await done).result.exitCode, 0);
});

test('ps sees a running prstat on the other terminal and Ctrl+C targets only its owner', pi, async () => {
    const {root, runtime, done} = startConsole();
    const pause = Promise.withResolvers(), sample = Promise.withResolvers();
    runtime.onPause = (ns, output) => { sample.resolve(output); return pause.promise; };
    await root.ready();
    const running = root.send('prstat -Z');
    assert.match(await sample.promise, /ZONEID/);
    const peer = port();
    const second = runtime.terminals.open(1, peer);
    await peer.ready();
    const listing = await peer.send('ps -ef');
    assert.match(listing, /prstat -Z/);
    assert.match(listing, /pts\/1/);
    runtime.interrupted = true;
    pause.resolve(1);
    assert.match(await running, /\^C/);
    assert.match(await root.send('print status=$?'), /\nstatus=130\n/);
    assert.doesNotMatch(await peer.send('print second'), /\^C|ZONEID/);
    await runtime.terminals.close(1);
    assert.equal((await second).exitCode, 129);
    root.send('exit');
    assert.equal((await done).result.exitCode, 0);
});

test('Ctrl+Z stops the foreground job and Ctrl+C can end it after fg', pi, async () => {
    const {root, runtime, done} = startConsole();
    let pauses = 0;
    runtime.onPause = () => {
        runtime.interrupted = pauses++ ? true : 'suspend';
        return 1;
    };
    await root.ready();
    const stopped = await root.send('/usr/bin/sleep 30');
    assert.match(stopped, /\^Z\n.*Stopped/);
    assert.match(await root.send('jobs -l'), /jobs -l\n.*Stopped/);
    const peer = port();
    const second = runtime.terminals.open(1, peer);
    await peer.ready();
    const listing = await peer.send('ps -eo pid,s,comm');
    assert.match(listing, / T \/usr\/bin\/sleep/);
    assert.doesNotMatch(listing, /\^Z/);
    assert.match(await root.send('fg %1'), /\^C/);
    assert.equal(pauses, 2);
    assert.match(await root.send('print status=$?'), /\nstatus=130\n/);
    assert.doesNotMatch((await peer.send('ps -eo pid,s,comm')).split('smartos# ps').at(-1), /\/usr\/bin\/sleep/);
    await runtime.terminals.close(1);
    await second;
    root.send('exit');
    assert.equal((await done).result.exitCode, 0);
    assert.equal(runtime.kernel.wait32(7, 0, 0, 1), -10);
});

test('extra terminals release child slots and close with the owning session', pi, async () => {
    const {root, runtime, done} = startConsole();
    await root.ready();
    for (let i = 0; i < 14; i++) {
        const peer = port();
        runtime.terminals.open(1, peer);
        assert.equal(await peer.ready(), 'smartos# ');
        await runtime.terminals.close(1);
    }
    const peers = [port(), port(), port()];
    const children = peers.map((p, i) => runtime.terminals.open(i + 1, p));
    await Promise.all(peers.map(p => p.ready()));
    assert.throws(() => runtime.terminals.open(4, port()));
    root.send('exit 3');
    assert.equal((await done).result.exitCode, 3);
    for (const result of await Promise.all(children)) assert.equal(result.exitCode, 129);
    assert.equal(runtime.kernel.wait32(7, 0, 0, 1), -10);
});

test('prstat can restore its terminal in its own SIGTSTP handler and resume', pi, async () => {
    const {root, runtime, done} = startConsole();
    let pauses = 0;
    runtime.onPause = () => {
        runtime.interrupted = pauses++ ? true : 'suspend';
        return 1;
    };
    await root.ready();
    const stopped = await root.send('prstat -Z');
    assert.match(stopped, /ZONEID[\s\S]*\^Z[\s\S]*Stopped/);
    assert.match(await root.send('jobs -l'), /jobs -l\n.*Stopped/);
    const resumed = await root.send('fg %1');
    assert.match(resumed, /fg %1[\s\S]*ZONEID[\s\S]*\^C/);
    assert.equal(pauses, 2);
    root.send('exit 0');
    const {result} = await done;
    assert.equal(result.exitCode, 0);
    assert.deepEqual(result.failures, []);
});
