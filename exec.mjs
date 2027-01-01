import {Terminals} from './boot/terminals.mjs';
import {retryStream, tcpWait} from './boot/transport.mjs';
import {spawnArgs} from './spawn.mjs';
import {amd64Args, deliverSignal, processCall, PendingLine} from './process.mjs';
import {openArchive} from './archive.mjs';

import {initialEnvironment, PAGE, TOP, STACK, page, commitAnonymous, initialize, readPath, readVector} from './image.mjs';
export {load} from './image.mjs';

export async function probe(module, archive, kernel) {
    return probeFiles(module, await openArchive(archive), kernel);
}

export async function probeFiles(module, read, kernel) {
    const vm = new WebAssembly.Instance(module).exports;
    const sys = kernel && new WebAssembly.Instance(kernel, {user: {store: vm.store}}).exports;
    return execute(vm, sys, await read('/sbin/init'), await read('/lib/ld.so.1'));
}

function segment(vm, addr, length, bytes, prot) {
    const flags = 4 | (prot & 2) | ((prot & 4) >> 2);
    for (let off = 0; off < length; off += PAGE)
        page(vm, addr + off, flags).set(bytes.subarray(off, off + PAGE));
}

export function guest(cpu, trace, argv = ['/sbin/init'], readLine) {
    if (!argv.length) throw Error('Missing guest executable');
    const program = argv[0];
    const create = typeof cpu === 'function' ? cpu : () => new WebAssembly.Instance(cpu).exports;
    const runtime = {
        vm: create(), program, create,
        segment: (...args) => segment(runtime.vm, ...args),
        async enter(sys, files, events, promising) {
            if (runtime.prepare) await runtime.prepare(sys);
            runtime.promising = promising;
            const interpreter = files.get('/lib/ld.so.1');
            runtime.kernel = sys;
            const servers = new Map();
            if (runtime.mountUsr) runtime.usrStatus = sys.shellUsr();
            if (runtime.multi && runtime.mountUsr) {
                const status = sys.shellRun();
                if (status) throw Error('Could not mount /var/run (errno ' + -status + ')');
            }
            if (runtime.multi && runtime.mountUsr && readLine) {
                runtime.terminals = new Terminals(runtime, (port, pid) =>
                    execute(runtime.vm, sys, runtime.image, interpreter, trace, argv,
                        output => port.readLine(output, events), runtime, events, servers, pid, port));
            }
            const boot = await execute(runtime.vm, sys, files.get(program), interpreter, trace, argv,
                readLine && (output => readLine(output, events)), runtime, events, servers);
            await runtime.terminals?.shutdown();
            const input = await runtime.diagnostics?.(boot, events);
            if (!input) return boot;

            const init = runtime.vm;
            const pid = sys.diagnosticShell();
            if (pid < 0) throw Error('Cannot start diagnostic shell (errno ' + -pid + ')');
            runtime.vm = create();
            boot.shell = await execute(runtime.vm, sys, runtime.image, interpreter, trace,
                ['/sbin/sh', '-i', '-p'], input, runtime, events, servers, pid);
            sys.finishChild(-1);
            runtime.vm = init;
            return boot;
        }
    };
    return runtime;
}

// The desktop watchdog can expire before a full instruction window.
export function transferPulse(runtime, sys) {
    const bytes = () => (runtime?.networkBytes ?? 0) + (runtime?.receiveBytes ?? 0) +
        (sys?.stageBytes?.() ?? 0);
    let last = bytes();
    return () => {
        const now = bytes();
        if (now - last < 4 * 1024 * 1024) return false;
        last = now;
        return true;
    };
}

// Each command starts at the current counters. Credit only new data
// consumed since the previous extension, never time spent in a wait.
export function executionProgress(runtime, sys) {
    const mib = 1024 * 1024;
    let received = runtime?.receiveBytes ?? 0;
    let downloaded = runtime?.networkBytes ?? 0;
    let staged = sys?.stageBytes?.() ?? 0;
    let transfers = 0, extensions = 0;
    return () => {
        const zfs = runtime?.receiveBytes ?? 0;
        const network = runtime?.networkBytes ?? 0;
        const file = sys?.stageBytes?.() ?? 0;
        if (extensions >= 128) return false;
        if (zfs - received < 4 * mib) {
            if (transfers >= 4 || Math.max(network - downloaded, file - staged) < 64 * mib)
                return false;
            transfers++;
        }
        received = zfs;
        downloaded = network;
        staged = file;
        extensions++;
        return true;
    };
}

function consoleText(sys) {
    return sys?.consoleSize ? new TextDecoder().decode(new Uint8Array(
        sys.memory.buffer, Number(sys.consoleBytes()), sys.consoleSize())) : '';
}

async function execute(vm, sys, executable, interpreter, trace, argv = ['/sbin/init'], readLine, runtime, events, servers = new Map(), rootPid = 1, terminal = runtime) {
    const interactive = readLine && argv[1] === '-i' && argv[0] === '/sbin/sh';
    // Standalone shells can use the mounted PI. Keep the recovery image
    // available for boot diagnostics or an archive without the amd64 shell.
    const native = interactive && runtime.mountUsr && !runtime.usrStatus &&
        !sys.prepareShell(1) && runtime.image[4] === 2 && !sys.loadLinker64();
    if (native) {
        argv = ['/usr/bin/amd64/ksh93', ...argv.slice(1)];
        executable = runtime.image;
    }
    let {app, linker} = initialize(vm, executable, native ? runtime.linker64 : interpreter,
        argv[0], argv, initialEnvironment(argv[0], runtime?.network));
    if (sys && rootPid === 1 && !sys.initArenas()) throw Error('vmem_init failed');
    const initTrace = rootPid === 1 && argv[0] === '/sbin/init';
    if (initTrace) sys?.initServices?.();
    if (native) sys.commitExec(64);
    function recordArgs(vector) {
        if (!sys?.procArgs) return;
        const bytes = new TextEncoder().encode(vector.join(' '));
        new Uint8Array(sys.memory.buffer, Number(sys.procArgs()), 80).set(bytes.subarray(0, 79));
        for (let i = 0; i < app.auxv.length; i += 2)
            sys.procAux(i / 2, app.auxv[i], app.auxv[i + 1]);
    }
    recordArgs(argv);
    if (interactive) sys.sessionStart();
    const queries = [], paths = [], objects = [];
    let mappings = [], caller, doorCalls = 0, deferred = 0;
    // fork copies pages, but their virtual ranges remain reserved until
    // the last inheriting process releases them, even after reparenting.
    let references = new Map();
    const waiters = runtime ? runtime.daemonWaiters ??= new Map() : new Map();
    function releaseMappings() {
        for (const m of mappings) {
            const count = references.get(m);
            if (count > 1) references.set(m, count - 1);
            else {
                references.delete(m);
                sys.release(m.base, m.length);
            }
        }
        mappings = [];
    }
    let fds = new Map(), parent;
    const opens = [], children = [], execs = [], attachments = [];
    let socketRequests = 0;
    let event, args, exitCode, limit, pollStop, clocks = 0, origin = 0n, instructions = 0n;
    const promising = runtime?.promising ?? WebAssembly.promising;
    const diskCall = runtime?.disk && promising(sys.fileCall);
    const zones = diskCall && typeof runtime.zvol === 'boolean' && !runtime.exchange;
    if (zones && rootPid === 1 && runtime.disk.extents)
        await promising(sys.restoreZones)();
    const mounted = () => zones && sys.zplMounted();
    const clockCall = sys?.clockCall && promising(sys.clockCall);
    const waitTimer = sys?.waitTimer && promising(sys.waitTimer);
    const park = sys?.park && promising(sys.park);
    const failures = [];
    // Park a child at a blocking pipe syscall. Its parent can now create
    // the next stage. waitid and empty reads hand control back to writers.
    // Only retry a syscall that made no progress. Its registers still
    // contain the original arguments, with the PC past the trap.
    const suspended = new Map(), stalled = new Set();
    let retry = false, pendingLine, promptSize;
    const terminalWait = promise => runtime?.terminals && !caller ?
        runtime.terminals.wait(terminal, vm, parent, promise) : promise;
    async function timedWait(address) {
        if (!runtime?.terminals || caller) return clockCall(199, address, 0, 0n);
        // Yield outside the kernel stack. Re-entering a suspended
        // clockCall would reuse its C stack on the compatibility worker.
        const ns = sys.sleepNs(address);
        if (ns < 0n) return Number(ns);
        const deadline = sys.monotonic() + ns;
        for (let left = ns; left > 0n; left = deadline - sys.monotonic()) {
            const wait = terminal.pause && terminal.canStop ? terminal.pause : runtime.idle;
            if (await terminalWait(wait(left)) || terminal.closing) return -4;
        }
        return 0;
    }
    function setQuantum(level) {
        parent.quantum = BigInt(1_000_000 - level * 40_000);
        parent.until = instructions + parent.quantum;
    }
    function restoreParent() {
        runtime.vm = vm = parent.vm;
        ({app, linker, fds, mappings} = parent);
        retry = Boolean(parent.retry);
        if (parent.daemon) references = parent.references;
        else if (!retry) vm.pair32(BigInt(parent.pid));
        parent = parent.previous;
    }
    // A server can block on a signal or semaphore after its last door
    // thread goes idle. Keep the blocking LWP asleep and retain the
    // door_return stack so a client can call the daemon after fork1.
    function parkDoor() {
        if (!parent || caller) return false;
        // A watcher can have sleeping siblings (for example fswatcher).
        // Its own children still need a scheduler, so only park a leaf.
        for (const job of suspended.values())
            if (job.owner === parent.pid) return false;
        let frame = args;
        if (vm.ax() !== 201n) {
            const from = Number(sys.identity(164));
            const to = sys.reserveServer();
            if (!to) return false;
            vm.switchLwp(from, to);
            frame = app.wide ? amd64Args(vm) :
                Array.from({length: 6}, (_, i) => Number(vm.arg32(i)));
        }
        if (sys.parkServer()) return false;
        servers.set(parent.pid, {vm, app, linker, fds, args: frame, mappings});
        restoreParent();
        return true;
    }
    function dispatchDoor(pid, legacy = false, committed = false) {
        const server = servers.get(pid);
        if (!server) throw Error('Missing door server address space');
        caller = {vm, app, linker, fds, mappings, server, pid, legacy, committed, tid: sys.identity(164)};
        ({vm, app, linker, fds, mappings} = server);
        runtime.vm = vm;
        const sp = Number(sys.dispatchCall(server.args[3], server.args[4]));
        if (sp < 0) {
            sys.abortCall();
            ({vm, app, linker, fds, mappings} = caller);
            runtime.vm = vm;
            caller = undefined;
            vm.result32(committed ? 0 : sp);
        } else vm.doorFrame(sp);
    }
    function parkListener(fd) {
        if (sys.parkListener(fd)) return false;
        // Keep pipe workers with the listener across the transition
        // from init to the inspection shell.
        const workers = new Map();
        for (const [id, child] of suspended) {
            if (child.owner !== parent.pid) continue;
            workers.set(id, child);
            suspended.delete(id);
        }
        waiters.set(parent.pid, {vm, app, linker, fds, mappings, references, workers, listener: true});
        restoreParent();
        return true;
    }
    function runWaiter() {
        const now = sys.monotonic();
        for (const [pid, job] of waiters) {
            if (job.listener) {
                if (!sys.listenerReady(pid)) continue;
            } else if (job.supervisor) {
                if (!sys.supervisorReady(pid)) continue;
            } else if (parent || ((job.deadline == null || now < job.deadline) &&
                (job.alarm || !sys.fifoReady(pid)))) continue;
            waiters.delete(pid);
            parent = {previous: parent, vm, app, linker, fds, pid, mappings, retry, references, listener: job.listener, daemon: true};
            runtime.vm = vm = job.vm;
            ({app, linker, fds, mappings, references} = job);
            if (job.listener || job.supervisor) {
                if (job.listener) {
                    sys.resumeListener(pid);
                    for (const [id, child] of job.workers) suspended.set(id, child);
                }
                else sys.resumeSupervisor(pid);
                retry = true;
                return;
            }
            if (job.alarm) {
                sys.resumeAlarm(pid);
                const frame = sys.deliverAlarm(TOP - STACK, TOP);
                if (!frame) throw Error('Cannot deliver daemon alarm');
                vm.signal32(Number(frame & 0xffffffffn), Number(frame >> 32n));
            } else vm.result32(sys.resumeFifo(pid, job.address));
            retry = false;
            return;
        }
    }
    function resumeChild(pid) {
        const child = suspended.get(pid);
        if (sys.resumeChild(pid)) throw Error('Cannot resume pipeline child');
        suspended.delete(pid);
        const {quantum, background} = child;
        parent = {previous: parent, vm, app, linker, fds, pid, mappings, retry: true,
            quantum, background, until: instructions + (quantum ?? 0n)};
        runtime.vm = vm = child.vm;
        ({app, linker, fds, mappings} = child);
        retry = child.retry;
    }
    function yieldChild(deadline, again = false) {
        if (!parent || parent.daemon || sys.yieldChild()) return false;
        const {pid, quantum, background} = parent;
        const owner = parent.previous?.pid ?? rootPid;
        suspended.set(pid, {owner, vm, app, linker, fds, mappings, quantum, background, deadline, retry: again});
        restoreParent();
        return true;
    }
    // Map insertion order rotates a yielded process behind its siblings.
    function nextChild() {
        const self = parent?.pid ?? rootPid;
        const now = sys.monotonic();
        let first;
        for (const [pid, child] of suspended) {
            if (child.owner !== self || stalled.has(pid) || sys.childStopped(pid)) continue;
            const deadline = child.deadline ?? 0n;
            if (deadline <= now) return {pid, deadline, delay: 0n};
            if (!first || deadline < first.deadline) first = {pid, deadline, delay: deadline - now};
        }
        return first;
    }
    // The worker owns only this terminal's job tree. A negative PGID
    // addresses children in that group, including pipeline producers.
    function signalJob(target, sig) {
        const caught = 128; // childSignal asks us to install a user frame
        const group = target < -1 ? -target : 0;
        let result;
        for (const pid of [...suspended.keys()]) {
            if (!group && pid !== target) continue;
            let action = sys.childSignal(pid, sig, group);
            if (action === -3) continue; // not a member of this job
            if (action === caught) {
                const child = suspended.get(pid);
                const pending = retry;
                resumeChild(pid);
                action = deliverSignal(vm, sys, sig, TOP - STACK, TOP, Boolean(child.retry || child.deadline));
                if (!yieldChild(action ? child.deadline : 0n, Boolean(action && child.retry)))
                    throw Error('Cannot save signal context');
                retry = pending;
            } else if (action > 0) {
                resumeChild(pid);
                exitChild(128 + action, action);
                retry = false;
            }
            if (action >= 0) result = 0;
            else result ??= action;
        }
        return result ?? sys.processInfo(37, target, sig);
    }
    async function blockPipe(args, write) {
        // A child can drain a full pipe while unrelated timer LWPs keep
        // each other asleep. Retry the pending write after the child runs.
        if (write && (runtime?.mountUsr || readLine) && nextChild()?.delay === 0n)
            return blockProcess();
        const from = Number(sys.identity(164));
        const to = sys.waitPipe(args[0], write, args[1], args[2]);
        if (to) {
            vm.result32(0);
            vm.switchLwp(from, to);
            return true;
        }
        return (runtime?.mountUsr || readLine || (initTrace && parent && !write)) && blockProcess();
    }
    async function blockProcess() {
        const next = nextChild();
        // If a grandchild is asleep, pass its wake time up the wait
        // chain instead of repeatedly trying waitid on its parent.
        if (next?.delay > 0n) {
            if (parent) return yieldChild(next.deadline, true);
            if (terminal.pause) await terminalWait(terminal.pause(next.delay));
            else await terminalWait(runtime.idle(next.delay));
            retry = true;
            return true;
        }
        stalled.add(parent?.pid ?? rootPid);
        if (!next) return yieldChild(undefined, true);
        resumeChild(next.pid);
        return true;
    }
    // A shell may leave a reader behind when interrupted or exiting.
    // Close its descriptors and release its address space before freeing
    // the owning process. The kernel unwinds children in the same order.
    function discardChildren(code = -1) {
        // Cleanup must preserve a fork return pair already installed for
        // the parent. It is not necessarily blocked at a syscall.
        const pending = retry;
        const self = parent?.pid ?? rootPid;
        for (const [pid, child] of suspended) {
            if (child.owner !== self) continue;
            // fg can move a previously background job back to this TTY.
            if (code === 130 && child.background &&
                sys.processInfo(39, 4, pid) !== sys.foregroundGroup(0)) continue;
            resumeChild(pid);
            exitChild(code);
        }
        retry = pending;
    }
    function exitChild(code, signal) {
        discardChildren();
        if (code >= 0) children.push({pid: parent.pid, code});
        releaseMappings();
        if (signal) sys.killChild(signal);
        else sys.finishChild(code);
        restoreParent();
    }
    function notice(text) {
        const bytes = new TextEncoder().encode(text);
        const dest = Number(sys.consoleNotice(bytes.length));
        if (dest) new Uint8Array(sys.memory.buffer, dest, bytes.length).set(bytes);
    }
    // Only unwind a foreground child of a shell. A stopped init chain or
    // in-flight door still needs the original register and server state.
    function failCommand() {
        if (!parent || caller || !(readLine || runtime?.mountUsr)) return false;
        const kind = event === 256 ? 'syscall' : 'cpu';
        const code = event === 256 ? Number(vm.ax()) : event;
        const pc = '0x' + vm.pc().toString(16);
        failures.push({pid:parent.pid, kind, code, pc});
        const text = '\nPID ' + parent.pid + ' · ' + kind + ' ' + code +
            ' at ' + pc + ' · command stopped (125)\n';
        notice(text);
        exitChild(125);
        return true;
    }
    const dispatchLimit = initTrace ? 4_194_304 : 2_097_152;
    const instructionLimit = initTrace ? 12_000_000_000n : 10_000_000_000n;
    // Bound stalled programs as before. A large receive needs multiple
    // windows for the producer and the isolated libzpool writer.
    let pulse = transferPulse(runtime, sys);
    let budgetStart = 0n, extend = executionProgress(runtime, sys);
    const progressInterval = 32_000_000n;
    let nextProgress = progressInterval;
    if (readLine && terminal?.onPause)
        terminal.pause = ns => terminal.onPause(ns, consoleText(sys));
    for (let step = 0; step <= dispatchLimit; step++) {
        if (readLine && runtime) {
            if (terminal.closing && !caller) { exitCode = 129; break; }
            terminal.canStop = Boolean((parent || suspended.size) && !parent?.daemon && !caller);
            if (terminal.interrupted && terminal.canStop) {
                const suspend = terminal.interrupted === 'suspend';
                terminal.interrupted = false;
                if (suspend) {
                    const group = sys.foregroundGroup(1);
                    if (group > 1 && !pendingLine) {
                        // Save nested producers before the leader. The shell
                        // then observes CLD_STOPPED through its normal waitid.
                        while (parent && yieldChild(0n, retry)) {}
                        if (!parent && signalJob(-group, 24) === 0) notice('^Z\n');
                    }
                    continue;
                }
                notice('^C\n');
                while (parent) exitChild(130);
                discardChildren(130);
                terminal.canStop = false;
            }
        }
        // Slice direct shell children. Nested programs using event ports
        // need their LWP dispatcher to run before the parent blocks.
        if (!caller && !parent?.daemon && waiters.size) runWaiter();
        if (!caller && parent && !parent.daemon && !parent.previous && (runtime.mountUsr || readLine)) {
            if (!parent.quantum) setQuantum(sys.adjustNice(0));
            if (!retry && instructions >= parent.until && yieldChild(0n)) continue;
        }
        if (caller?.resumeReply && caller.tid === sys.identity(164)) retry = true;
        if (retry) {
            retry = false;
            event = 256;
        } else {
            stalled.clear();
            const error = sys?.parkError?.();
            if (error === 1) vm.pair32(62n << 32n);
            else if (error) vm.result32(error > 1 ? error - 1 : error);
            const before = vm.count();
            const start = sys?.userTime && sys.monotonic();
            const budget = !caller && parent?.quantum ? Number(parent.until - instructions) : 1_000_000;
            event = vm.runPair ? vm.runPair(sys, budget) : vm.run(budget);
            if (sys?.userTime) sys.userTime(sys.monotonic() - start);
            instructions += vm.count() - before;
        }
        args = event !== 256 ? [] : app.wide ? amd64Args(vm) :
            Array.from({length: 6}, (_, i) => Number(vm.arg32(i)));
        if (!args) {
            vm.result32(-14);
            continue;
        }
        if (step === dispatchLimit || instructions - budgetStart >= instructionLimit) {
            if (!extend()) {
                limit = step === dispatchLimit ? 'dispatch' : 'instruction';
                break;
            }
            step = 0;
            budgetStart = instructions;
        }
        if (readLine && terminal?.commandProgress && instructions - origin >= nextProgress) {
            await terminalWait(terminal.commandProgress(instructions - origin, consoleText(sys), pulse()));
            nextProgress = instructions - origin + progressInterval;
        }
        if (event === 0) {
            if (vm.runPair) {
                const from = Number(sys.identity(164));
                const to = sys.switchLwp(0);
                if (to) vm.switchLwp(from, to);
            }
            continue;
        }
        if (event === 256) sys?.procPages?.(vm.mappedPages());
        trace?.(event, Number(vm.ax()), args, vm);
        if (event === 256 && vm.ax() === 247n) socketRequests++;
        if (caller && event === 256 && [1n, 59n, 142n, 143n].includes(vm.ax())) break;
        if (sys?.beginCall && event === 256 && vm.ax() === 201n) {
            const op = args[5];
            if (op === 3) {
                const pid = sys.beginCall(args[0], args[1]);
                if (pid < 0) {
                    vm.result32(pid);
                    continue;
                }
                dispatchDoor(pid);
                continue;
            }
            if (op === 9) {
                vm.result32(sys.doorCred(args[0]));
                continue;
            }
            if (op === 10 && caller &&
                (caller.tid === sys.identity(164) || args[0] || args[1] || args[2])) {
                // Legacy libsysevent wakes a separate condition-waiting
                // handler before returning the acknowledgement.
                if (caller.legacy && !caller.resumeReply && caller.tid === sys.identity(164)) {
                    const to = sys.switchLwp(0);
                    if (to) {
                        caller.resumeReply = true;
                        vm.switchLwp(Number(caller.tid), to);
                        continue;
                    }
                }
                const rc = sys.replyCall(...args);
                if (rc === 1) {
                    const from = Number(sys.identity(164));
                    const to = sys.switchLwp(2);
                    if (!to) break;
                    vm.switchLwp(from, to);
                    doorCalls++;
                    continue;
                }
                if (rc) {
                    vm.result32(rc);
                    continue;
                }
                const committed = caller.committed;
                caller.server.args = args;
                ({vm, app, linker, fds, mappings} = caller);
                runtime.vm = vm;
                caller = undefined;
                const result = sys.endCall();
                if (!result && ++doorCalls % 4096 === 0) {
                    runtime.progress?.(events, 'Completed door calls · ' + doorCalls +
                        '\nInstructions retired by kwemu · ' + instructions);
                }
                vm.result32(committed ? 0 : result);
                continue;
            }
        }
        if (runtime && event === 256 && vm.ax() === 142n && args[0] < 2) {
            const parentId = Number(sys.identity(20) & 0xffffffffn);
            const pid = sys.fork32(args[0], args[1]);
            if (pid < 0) {
                vm.result32(pid);
                continue;
            }
            // All kwemu pointers are offsets in the same wasm module layout.
            // Copy while stopped at the syscall, before writing either return pair.
            parent = {previous: parent, vm, app, linker, fds, pid, mappings};
            mappings = mappings.slice();
            for (const m of mappings) references.set(m, (references.get(m) ?? 1) + 1);
            const clone = runtime.create();
            const src = new Uint8Array(vm.memory.buffer);
            const dst = new Uint8Array(clone.memory.buffer);
            // Preserve CPU state on both sides of the untouched frame pool.
            const end = Number(vm.unusedEnd());
            dst.set(src.subarray(0, Number(vm.unusedStart())));
            dst.set(src.subarray(end), end);
            clone.afterFork();
            runtime.vm = vm = clone;
            fds = new Map(fds);
            vm.pair32(1n << 32n | BigInt(parentId));
            continue;
        }
        if (runtime && event === 256 && (vm.ax() === 59n || vm.ax() === 143n)) {
            const spawn = vm.ax() === 143n;
            const name = readPath(vm, args[0]);
            const packed = spawn && spawnArgs(vm, args);
            if (typeof packed === 'number') {
                vm.result32(packed);
                continue;
            }
            let vector = spawn ? packed.argv : readVector(vm, args[1], app.wide);
            const env = spawn ? packed.environment : readVector(vm, args[2], app.wide);
            if (name == null || !vector || !env) {
                vm.result32(-14);
                continue;
            }
            runtime.script = undefined;
            const error = sys.prepareImage(args[0]);
            if (error) {
                vm.result32(error);
                continue;
            }
            if (runtime.script)
                vector = [...runtime.script, name, ...vector.slice(1)];
            const next = runtime.create();
            let image;
            try {
                const wide = runtime.image[4] === 2;
                if (wide && !runtime.linker64 && sys.loadLinker64()) {
                    vm.result32(-48);
                    continue;
                }
                image = initialize(next, runtime.image, wide ? runtime.linker64 : interpreter, runtime.script?.[0] ?? name, vector, env);
            } catch (e) {
                vm.result32(e.message === 'Guest arguments too long' ? -7 : -8);
                continue;
            }
            if (spawn) {
                // Validate the whole image before creating the child. Its
                // fresh CPU never needs a copy of the parent address space.
                if (packed.dup?.some(([from]) => {
                    const flags = sys.fileCall(62, from, 1); // F_GETFD
                    return flags < 0 || (flags & 2); // FD_CLOFORK
                })) {
                    vm.result32(-9);
                    continue;
                }
                const pid = sys.fork32(0, 0);
                if (pid < 0) {
                    vm.result32(pid);
                    continue;
                }
                parent = {previous: parent, vm, app, linker, fds, pid, mappings};
                fds = new Map(fds);
                mappings = [];
                for (const [from, to] of packed.dup ?? []) {
                    if (sys.fileCall(62, from, 9, to) !== to) throw Error('spawn dup2 failed');
                    fds.set(to, fds.get(from));
                }
            } else releaseMappings();
            ({app, linker} = image);
            sys.commitExec(app.wide ? 64 : 32, packed?.resetPipe ? 1 : 0);
            recordArgs(vector);
            runtime.vm = vm = next;
            const pid = parent?.pid ?? rootPid;
            execs.push({pid, name, argv: vector});
            runtime.progress?.(events, 'PID ' + pid + ' exec ' + name);
            continue;
        }
        if (event === 256 && vm.ax() === 1n) {
            if (parent) {
                exitChild(args[0] & 255);
                continue;
            }
            exitCode = args[0] & 255;
            break;
        }
        if (event === 257 && sys?.monotonic &&
            (vm.ax() === 3n || (vm.ax() === 4n && sys.userTime))) {
            const now = vm.ax() === 3n ? sys.monotonic() : sys.userTime(0n);
            if (app.wide) vm.result64(now);
            else vm.realtime(Number(now & 0xffffffffn), Number(now >> 32n));
            clocks++;
        } else if (event === 257 && vm.ax() === 5n) {
            const ms = Date.now();
            vm.realtime(Math.floor(ms / 1000), (ms % 1000) * 1_000_000);
            clocks++;
        } else if (sys && event === 256 && vm.ax() === 139n) {
            const result = sys.query(...args.slice(0, 3));
            queries.push({cmd: args[0], result});
            vm.result32(result);
        } else if (sys && event === 256 && (vm.ax() === 115n ||
            (vm.ax() === 214n && sys.mapFile))) {
            if (args.includes(-1)) break;
            // i386 mmap64 passes the high offset word after the low
            // word. All boot volumes are smaller than 4 GiB.
            if (vm.ax() === 214n && vm.arg32(6) !== 0n) {
                vm.result32(-22);
                continue;
            }
            const file = sys.mapFile && args[4] !== 0xffffffff;
            if (!file && args[3] & 0x10) {
                // A valid stack mapping above 2 GiB is not a negative errno.
                vm.result64(BigInt(commitAnonymous(vm, mappings, args)));
                continue;
            }
            const base = file ? sys.mapFile(...args) : sys.reserve(...args);
            if (base < 0) {
                if (!file && !readLine && !runtime?.mountUsr) break;
                vm.result32(base);
                continue;
            }
            const length = args[1], prot = args[2];
            if (!file && prot) segment(vm, base, length, new Uint8Array(), prot);
            const privateAnon = !file && (args[3] & 0x103) === 0x102;
            mappings.push({base, length, prot, privateAnon});
            vm.result32(base);
        } else if (sys?.brk32 && event === 256 && vm.ax() === 17n) {
            vm.result32(sys.brk32(app.end, args[0]));
        } else if (sys?.attachDoor && event === 256 && vm.ax() === 21n) {
            const options = app.wide ? 0 : Number(vm.arg32(6));
            const rc = !args[0] ? sys.attachDoor(...args) :
                zones ? await promising(sys.mountUfs)(...args, options) : sys.mountUfs(...args, options);
            if (!rc && !args[0]) attachments.push({pid: parent?.pid ?? rootPid, path: readPath(vm, args[1])});
            vm.result32(rc);
        } else if (park && event === 256 && vm.ax() === 77n && !args[0]) {
            const from = Number(sys.identity(164));
            // A helper thread can be blocked indefinitely on the VM event
            // stream while the main thread is parked. Keep both together.
            const inspect = parent?.listener || (initTrace && parent && !runtime?.network);
            const to = await park(args[2], args[1], caller ? 1 : inspect ? 2 : 0);
            if (to === -11) {
                if (!caller) {
                    if (inspect && parkListener(-1)) continue;
                    if (!args[1] && parkDoor()) continue;
                    break;
                }
                const serverTid = sys.deferCall();
                if (!serverTid) break;
                vm.result32(0);
                vm.switchLwp(from, serverTid);
                caller.server.args = app.wide ? amd64Args(vm) :
                    Array.from({length: 6}, (_, i) => Number(vm.arg32(i)));
                ({vm, app, linker, fds, mappings} = caller);
                runtime.vm = vm;
                caller = undefined;
                deferred++;
                const clientTid = Number(sys.identity(164));
                const next = sys.switchLwp(7);
                if (!next) break;
                vm.result32(0);
                vm.switchLwp(clientTid, next);
                continue;
            }
            vm.result32(Math.min(0, to));
            if (to > 0) vm.switchLwp(from, to);
        } else if (sys?.timerCall && !app.wide && event === 256 &&
            (vm.ax() === 27n || vm.ax() === 157n || vm.ax() === 158n ||
            (vm.ax() >= 194n && vm.ax() <= 198n))) {
            vm.result32(sys.timerCall(Number(vm.ax()), ...args));
        } else if (clockCall && sys?.sleepLwp && event === 256 && vm.ax() === 199n) {
            const from = Number(sys.identity(164));
            const to = sys.sleepLwp(args[0]);
            if (!to && !caller && parent && (runtime.mountUsr || readLine)) {
                vm.result32(0);
                if (yieldChild(sys.sleepDeadline())) continue;
            }
            vm.result32(to ? Math.min(0, to) : await clockCall(199, args[0], args[1], 0n));
            if (to > 0) vm.switchLwp(from, to);
        } else if (clockCall && event === 256 && [156n, 191n, 193n, 199n].includes(vm.ax())) {
            vm.result32(await clockCall(Number(vm.ax()), args[0], args[1], BigInt(Date.now())));
        } else if (clockCall && event === 256 && vm.ax() === 182n &&
            args[0] === 6 && args[4] === 1 && args[5] && !app.wide) {
            // Timed port_getn. Yield to a producer before idling the worker.
            let result = sys.portCall(...args);
            if (result === -11) {
                const from = Number(sys.identity(164));
                const to = sys.waitPort(args[1], args[2], args[5]);
                if (to > 0) {
                    vm.pair32(1n);
                    vm.switchLwp(from, to);
                    continue;
                }
                result = to || await timedWait(args[5]) || -62;
            }
            if (result === -62) vm.pair32(62n << 32n);
            else vm.result32(result);
        } else if (sys?.adjustNice && event === 256 && vm.ax() === 34n) {
            const level = sys.adjustNice(args[0]);
            vm.result32(level);
            // Lower priority by shortening the process turn. No guest
            // priority setting changes the host worker's scheduling.
            if (level > 0 && parent?.quantum && !caller) setQuantum(level);
        } else if (!caller && event === 256 && vm.ax() === 37n && args[0] === 0 &&
            [23, 24, 26, 27].includes(args[1]) && parent && sys.processInfo(39, 0) > 1) {
            // Foreground programs can reset SIGTSTP to the default and
            // signal their group from a handler after restoring the TTY.
            const group = sys.processInfo(39, 0);
            vm.result32(0);
            if (yieldChild(0n)) signalJob(-group, args[1]);
        } else if (!caller && event === 256 && vm.ax() === 37n && args[1] && suspended.size) {
            vm.result32(signalJob(args[0] | 0, args[1]));
        } else if (initTrace && parent && !caller && event === 256 && vm.ax() === 107n &&
            !sys.parkSupervisor(...args)) {
            waiters.set(parent.pid, {vm, app, linker, fds, mappings, references, supervisor: true});
            restoreParent();
        } else if (suspended.size && !caller && event === 256 && vm.ax() === 107n) {
            const result = sys.wait32(...args);
            if (result === -11 && await blockProcess()) continue;
            vm.result32(result);
        } else if (sys?.waitLwp && event === 256 && vm.ax() === 167n) {
            const from = Number(sys.identity(164));
            const to = sys.waitLwp(args[0], args[1]);
            if (to === -11 && !caller && parent && await blockProcess()) continue;
            vm.result32(Math.min(0, to));
            if (to > 0) vm.switchLwp(from, to);
        } else if (sys?.exitLwp && event === 256 && vm.ax() === 160n) {
            const from = Number(sys.identity(164));
            const to = sys.exitLwp();
            // The last runnable LWP can finish while a peer is blocked
            // writing to a child. Let the child drain it, then retry exit.
            if (to === -11 && !caller) {
                if (nextChild() && await blockProcess()) continue;
                const delay = sys.exitDelay();
                if (delay >= 0n) {
                    if (delay) await terminalWait(terminal.pause && terminal.canStop ?
                        terminal.pause(delay) : runtime.idle(delay));
                    retry = true;
                    continue;
                }
            }
            if (to > 0) vm.switchLwp(from, to);
            else if (!failCommand()) break;
            continue;
        } else if (event === 256 && vm.ax() === 152n && args[0] === 15 && args[1] === 5) {
            const pid = sys.processInfo(152, ...args);
            if (pid > 0) dispatchDoor(pid, true);
            else vm.result32(pid);
        } else if (sys?.identity && event === 256 && processCall(vm, sys, args, TOP, STACK)) {
            continue;
        } else if (!caller && parent && !app.wide && event === 256 && vm.ax() === 182n &&
            args[0] === 5 && !args[5] && await blockProcess()) {
            // A file watcher can rearm and block in port_get while its
            // stdin peer sleeps. Retry when the producer gets a turn.
            continue;
        } else if (parent && event === 256 && (vm.ax() === 29n ||
            (vm.ax() === 96n && args[0]) ||
            (vm.ax() === 201n && args[5] === 10 && !args[0] && !args[1] && !args[2]))) {
            const deadline = !app.wide && !caller && vm.ax() === 29n && sys.parkAlarm?.();
            if (deadline) {
                waiters.set(parent.pid, {vm, app, linker, fds, mappings, references, deadline, alarm: true});
                restoreParent();
            } else if (!parkDoor()) break;
        } else if (sys?.mapObject && event === 256 && vm.ax() === 127n) {
            const result = sys.mapObject(...args);
            if (!result) objects.push(fds.get(args[0]));
            vm.result32(result);
        } else if (sys?.seek && event === 256 && (vm.ax() === 19n || vm.ax() === 175n)) {
            const wide = vm.ax() === 175n;
            const offset = app.wide ? vm.arg64(1) : wide ? BigInt(args[2] | 0) << 32n | BigInt(args[1]) : BigInt(args[1] | 0);
            if (wide || app.wide) {
                const whence = args[wide ? 3 : 2];
                const pos = whence === 2 && mounted() ?
                    await promising(sys.seek64)(args[0], offset, whence) : sys.seek64(args[0], offset, whence);
                if (app.wide) vm.result64(pos);
                else if (pos >= 0n) vm.pair32(pos);
                else vm.result32(Number(pos));
            } else vm.result32(args[2] === 2 && mounted() ?
                await promising(sys.seek)(args[0], offset, args[2]) : sys.seek(args[0], offset, args[2]));
        } else if (sys?.socketCall && event === 256 && vm.ax() >= 230n && vm.ax() <= 246n) {
            const call = Number(vm.ax());
            const invoke = () => sys.socketCall(call, ...args);
            const rc = invoke();
            // Local socketpair send/recv share the ordinary pipe wait path.
            if (rc === -11 && !caller && (call === 237 || call === 240) &&
                !(args[3] & 0x80) && sys.blockingPipe(args[0]) && await blockPipe(args, call === 240))
                continue;
            // Empty blocking accept: suspend the listener just like sleep.
            // A prepared one-shot still fails fast on a mismatched port.
            if (call === 234 && rc === -11 && readLine && parent && !caller &&
                (runtime.previewCommand !== terminal || parent.background) &&
                sys.blockingAccept(args[0]) && yieldChild(sys.monotonic() + 100_000_000n, true)) {
                // An accept retry re-arms its timer without retiring a
                // guest instruction. Let waitid propagate the new deadline.
                stalled.clear();
                continue;
            }
            vm.result32(rc === tcpWait ? await retryStream(runtime, invoke, false) : rc);
        } else if (sys?.fileCall && event === 256 && [3, 4, 5, 6, 7, 9, 10, 12, 14, 15, 16, 18, 28, 33, 41, 42, 45, 48, 54, 56, 58, 62, 64, 65, 66, 67, 68, 69, 79, 80, 81, 88, 89, 90, 93, 94, 101, 102, 103, 104, 110, 113, 118, 120, 122, 134, 173, 174, 183, 185, 200, 213, 215, 216, 217, 218, 219, 222, 223, 225, 255].includes(Number(vm.ax()))) {
            const call = Number(vm.ax());
            const params = args.slice(0, 5);
            if (app.wide && (call === 173 || call === 174)) {
                params[4] = Number(vm.arg64(3) >> 32n);
            }
            if (diskCall && ((call === 54 && (args[1] >>> 8) === 0x5a) ||
                ([3, 4, 54, 58, 173, 174, 222, 223].includes(call) && sys.diskFd(params[0])))) {
                const response = await diskCall(call, ...params);
                if (call === 54 && response > 0 && (args[1] === 0x5a17 || args[1] === 0x5a42)) {
                    dispatchDoor(response, true, true);
                    continue;
                }
                if (response === -11 && call === 54 && args[1] === 0x5a1b &&
                    !caller && await blockProcess()) continue;
                vm.result32(response);
                continue;
            }
            if (call === 183 && args[3] && sys.fifoPoll(args[0], args[1])) {
                const ns = args[2] ? sys.sleepNs(args[2]) : undefined;
                const result = ns < 0n ? Number(ns) : (caller || !parent) ? -48 :
                    sys.parkFifo(args[0], args[3], ns === 0n);
                if (result === -48) {
                    if (failCommand()) continue;
                    break;
                }
                if (result !== -11) vm.result32(result);
                else {
                    const deadline = ns == null ? undefined : sys.monotonic() + ns;
                    waiters.set(parent.pid, {vm, app, linker, fds, mappings, references, address: args[0], deadline});
                    restoreParent();
                }
                continue;
            }
            const timedBySignal = call === 183 && !args[2] && waitTimer && sys.timerArmed();
            const invoke = () => call === 183 ?
                (args[3] ? -48 : sys.pollFiles(args[0], args[1], Boolean(args[2] || timedBySignal))) :
                sys.fileCall(call, ...params);
            // A mounted dataset may suspend for path or descriptor I/O.
            // Retain the usual fd bookkeeping and pipe/console handling.
            let result = call !== 183 && mounted() ? await diskCall(call, ...params) : invoke();
            // A synchronous SEV_PUBLISH returns the parked subscriber PID.
            if (call === 54 && args[1] === 0x53455601 && result > 0) {
                dispatchDoor(result);
                continue;
            }
            if (result === -11 && !caller && (call === 3 || call === 4) &&
                sys.blockingPipe(args[0]) && await blockPipe(args, call === 4))
                continue;
            if (result === tcpWait) {
                vm.result32(await retryStream(runtime, invoke, call === 183, args[2], app.wide));
                continue;
            }
            if (timedBySignal && !result) {
                const frame = await waitTimer(TOP - STACK, TOP);
                if (frame) {
                    vm.signal32(Number(frame & 0xffffffffn), Number(frame >> 32n));
                    continue;
                }
                result = -48;
            }
            if (call === 183 && !result && args[2]) {
                // Let the threaded resolver run while curl polls its wake-up fd.
                if (runtime?.network && !app.wide) {
                    const from = Number(sys.identity(164));
                    const to = sys.switchLwp(0);
                    if (to > 0) {
                        vm.result32(0);
                        vm.switchLwp(from, to);
                        continue;
                    }
                }
                result = await timedWait(args[2]);
            }
            if (call === 54 && result === -11 && args[1] === 0xd001) {
                const from = Number(sys.identity(164));
                // Before sleeping in /dev/poll give a pipe worker a chance
                // to consume commands and write its reply.
                if (!caller && nextChild()?.delay === 0n && await blockProcess()) continue;
                const inspect = (initTrace || parent?.listener) && !runtime?.network && !caller;
                const to = await promising(sys.waitDevpoll)(args[0], args[2], inspect);
                if (inspect && to === -11 && parent && parkListener(args[0])) continue;
                if (inspect && to === -62) {
                    pollStop = execs.findLast(e => e.pid === parent?.pid)?.name ?? argv[0];
                    break;
                }
                vm.result32(Math.min(0, to));
                if (to > 0) vm.switchLwp(from, to);
                continue;
            }
            if (call === 54 && result === -11 && [0x63746501, 0x63746502].includes(args[1])) {
                const from = Number(sys.identity(164));
                const to = sys.switchLwp(5);
                if (!to) break;
                vm.switchLwp(from, to);
                continue;
            }
            if ((call === 183 || (call === 3 && sys.consoleFd(args[0]))) && result === -11) {
                if (!readLine) {
                    if (failCommand()) continue;
                    break;
                }
                if (parent && pendingLine) {
                    vm.result32(-5); // background reader cannot take console input
                    continue;
                }
                if (!parent && (suspended.size || pendingLine || waiters.size)) {
                    for (const child of suspended.values()) child.background = true;
                    if (!pendingLine) pendingLine = new PendingLine(readLine(consoleText(sys)));
                    else if (promptSize !== sys.consoleSize()) terminal.onPromptOutput?.(consoleText(sys));
                    promptSize = sys.consoleSize();
                    const next = nextChild();
                    let delay = next?.delay;
                    if (waiters.size) {
                        const now = sys.monotonic();
                        for (const {deadline} of waiters.values())
                            if (deadline != null && (delay == null || deadline - now < delay))
                                delay = deadline - now;
                    }
                    if (!runtime.terminals) runtime.previewLine = pendingLine;
                    const entered = await terminalWait(pendingLine.wait(delay));
                    if (!runtime.terminals) runtime.previewLine = undefined;
                    if (!entered) {
                        if (next && next.deadline <= sys.monotonic()) resumeChild(next.pid);
                        else retry = true;
                        continue;
                    }
                }
                const line = pendingLine && !parent ? pendingLine.value : await terminalWait(readLine(consoleText(sys)));
                if (!parent) pendingLine = undefined;
                const bytes = new TextEncoder().encode(line == null ? '' : line + '\n');
                if (bytes.length > 4096) throw Error('Console line too long');
                new Uint8Array(sys.memory.buffer, Number(sys.lineBuffer()), bytes.length).set(bytes);
                if (sys.feed(bytes.length)) throw Error('Console buffer full');
                step = 0;
                origin = budgetStart = instructions;
                extend = executionProgress(runtime, sys);
                pulse = transferPulse(runtime, sys);
                nextProgress = progressInterval;
                result = invoke();
            }
            if (call === 5 || call === 225 || call === 68 || call === 69) {
                const path = readPath(vm, params[call === 68 || call === 69 ? 1 : 0]);
                opens.push({path, result});
                if (result >= 0) {
                    fds.set(result, path);
                    if (path === '/etc/svc/repository.db')
                        runtime?.progress?.(events, 'svc.configd opened ' + path);
                }
            }
            if (!result && call === 41 && !args[2]) {
                for (const fd of fds.keys())
                    if (fd >= args[0] && fd <= args[1]) fds.delete(fd);
            }
            if (result === 0 && vm.ax() === 6n) fds.delete(args[0]);
            vm.result32(result);
        } else if (sys?.config && event === 256 && vm.ax() === 137n) {
            const result = sys.config(args[0]);
            vm.result32(result);
        } else if (sys?.resolve && event === 256 && vm.ax() === 209n) {
            const path = readPath(vm, args[0]);
            const result = mounted() ? await promising(sys.resolve)(...args.slice(0, 3)) : sys.resolve(...args.slice(0, 3));
            paths.push({path, result});
            vm.result32(result);
        } else if (sys?.identity && event === 256 && vm.ax() === 131n && args[2] === 8) {
            // memcntl(MC_INHERIT_ZERO) applies only to private anonymous memory.
            const [addr, len] = args;
            const valid = !args[3] && !args[4] && !args[5] &&
                mappings.some(m => m.privateAnon && addr >= m.base &&
                    addr + len <= m.base + Math.ceil(m.length / PAGE) * PAGE);
            vm.result32(valid ? vm.inheritZero(addr, len) : -22);
        } else if (sys?.identity && event === 256 && vm.ax() === 131n && args[2] === 7) {
            // No HAT large pages. libumem can retry using base pages.
            vm.result32(-48);
        } else if (sys && event === 256 && vm.ax() === 131n) {
            // memcntl(MC_ADVISE, MADV_WILLNEED) for the loader itself.
            if (args[2] !== 4 || args[3] !== 3 || args[4] || args[5] ||
                !vm.resident(args[0], args[1])) {
                if (!readLine && !runtime?.mountUsr) break;
                vm.result32(-48);
            } else vm.result32(0);
        } else if (!failCommand()) {
            break;
        }
    }
    const path = event === 256 && vm.ax() === 209n ? readPath(vm, args[0]) : undefined;
    const output = consoleText(sys);
    const result = {program: argv[0], failures, limit, pollStop, doorCalls, deferred, pid: caller?.pid ?? parent?.pid ?? rootPid, children, execs, attachments, servers: [...servers.keys()], waiters: [...waiters.keys()], socketRequests, exitCode, output, path, paths, opens, objects, args, queries, mappings, interpreter: app.interp, entry: linker.entry, clocks, event,
        pc: Number(vm.pc()), eax: Number(vm.ax()), fault: event === 2 ? Number(vm.fault()) : undefined,
        instructions: Number(instructions)};
    // Preserve the stopped VM's diagnostics while unwinding every active
    // and suspended child, even at instruction and dispatch limits.
    if (caller) {
        sys.abortCall();
        ({vm, app, linker, fds, mappings} = caller);
        runtime.vm = vm;
    }
    while (parent) exitChild(-1);
    discardChildren();
    if (terminal !== runtime) releaseMappings();
    return result;
}

export function describe(result) {
    const hex = n => '0x' + n.toString(16);
    const names = {201: result.args[5] === 10 ? 'door_return' : 'door', 142: 'forksys', 115: 'mmap', 131: 'memcntl', 137: 'sysconfig', 139: 'systeminfo', 209: 'resolvepath'};
    const stop = result.pollStop ? result.pollStop + ' waiting on /dev/poll during offline startup' :
        result.limit ? 'Reached ' + result.limit + ' limit' : result.event === 256
        ? 'System call ' + result.eax + (names[result.eax] ? ' (' + names[result.eax] + ')' : '')
        : 'kwemu event ' + result.event + (result.fault == null ? '' : ' at ' + hex(result.fault));
    return [
        'Mapped ' + result.program + ' and ' + result.interpreter,
        'Entered i386 runtime linker at ' + hex(result.entry),
        'Clock requests served · ' + result.clocks,
        ...result.queries.map(q => 'illumos systeminfo(' + q.cmd + ') returned ' + q.result),
        ...result.mappings.map(m => 'vmem reserved ' + m.length + ' bytes (rounded to pages) at ' + hex(m.base)),
        ...result.paths.map(p => 'resolvepath(' + p.path + ') returned ' + p.result),
        ...result.objects.map(path => 'mmapobj · ' + path),
        ...result.opens.map(o => 'open(' + o.path + ') returned ' + o.result),
        ...result.execs.map(e => 'PID ' + e.pid + ' exec ' + e.name + ' · ' + e.argv.join(' ')),
        ...result.attachments.map(d => 'PID ' + d.pid + ' attached door ' + d.path),
        ...result.servers.map(pid => 'PID ' + pid + ' registered as a door server'),
        ...(result.doorCalls ? ['Completed door calls · ' + result.doorCalls] : []),
        ...(result.deferred ? ['Deferred door calls · ' + result.deferred] : []),
        ...(result.socketRequests ? ['sockconfig · ' + result.socketRequests + ' requests returned ENOTSUP'] : []),
        ...result.failures.map(f => 'PID ' + f.pid + ' · ' + f.kind + ' ' + f.code + ' at ' + f.pc),
        ...result.children.map(child => 'PID ' + child.pid + ' exited with status ' + child.code),
        ...(result.output ? ['Console', result.output] : []),
        'Instructions retired by kwemu · ' + result.instructions,
        result.exitCode == null ? 'PID ' + result.pid + ' · ' + stop + ' · stopped at PC ' + hex(result.pc) : 'Exited with status ' + result.exitCode,
        ...(result.path ? ['Requested path · ' + result.path] : [])
    ].join('\n');
}
