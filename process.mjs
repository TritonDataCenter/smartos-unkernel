// Positions of pointers and sizes in the amd64 calls used by the loader,
// file and process adapters. Scalar int arguments may contain stale upper
// bits, as may unused registers. Reject unrepresentable addresses before
// dispatching to the low-address guest mappings.
const addressArgs = {
    3:[1,2], 4:[1,2], 5:[0], 10:[0], 12:[0], 14:[0], 15:[0], 16:[0], 17:[0],
    18:[0,1], 28:[1], 33:[0], 43:[0], 45:[1], 48:[1], 57:[0], 59:[0,1,2], 64:[1,3], 66:[1,2], 67:[1,2],
    68:[1], 69:[1], 74:[1,2,3,4], 80:[0], 81:[1,2], 88:[0,1], 89:[0,1], 90:[0,1,2], 95:[1,2], 96:[0], 97:[0,1],
    98:[1,2], 99:[1], 100:[1], 102:[1], 103:[0,1], 104:[1], 105:[0], 107:[2],
    113:[0], 115:[0,1,5], 116:[0,1], 117:[0,1], 122:[1], 126:[0,1],
    127:[2,3,4], 128:[1], 129:[1], 131:[0,1], 134:[0,1], 135:[0], 139:[1,2],
    143:[0,1,2,3,4], 156:[0], 159:[0,2], 166:[2], 167:[1], 168:[0], 170:[0,1,2], 171:[0], 172:[0], 173:[1,2], 174:[1,2],
    183:[0,2,3], 188:[1], 191:[1], 193:[1], 199:[0,1], 209:[0,1,2], 210:[0,1,2],
    220:[1], 221:[1], 232:[1], 234:[1,2], 235:[1], 237:[1,2], 240:[1,2], 243:[1,2], 244:[1,2], 245:[3,4], 246:[3],
    254:[0,1,2]
};

// pset_info, pset_getloadavg and pset_list use different pointer slots.
const psetAddresses = {3:[2,3,4], 5:[2], 6:[1,2]};

// Door subcodes define which arguments contain pointers or size_t.
const doorAddresses = {
    0:[0,1], 2:[1], 3:[1], 9:[0], 10:[0,1,2,3,4], 11:[2], 12:[2]
};

const eventAddresses = {2:[2], 5:[2,3,4], 6:[2,3,4]};

export function amd64Args(vm) {
    const args = Array.from({length: 6}, (_, i) => vm.arg64(i));
    const call = Number(vm.ax());
    const positions = call === 54 && (args[1] & 0xffffff00n) === 0x53455600n ? [2] :
        call === 152 && BigInt.asUintN(32, args[0]) === 15n ?
            eventAddresses[Number(BigInt.asUintN(32, args[1]))] :
        call === 201 ? doorAddresses[Number(BigInt.asUintN(32, args[5]))] :
        call === 207 ? psetAddresses[Number(BigInt.asUintN(32, args[0]))] :
        call === 227 && BigInt.asUintN(32, args[0]) === 6n ? [1] : addressArgs[call];
    if (positions?.some(i => args[i] < 0n || args[i] > 0xffffffffn)) return;
    return args.map(value => Number(BigInt.asUintN(32, value)));
}

// Exchange the native register set without retaining guest memory views
// across a kernel call. The CPU keeps the interrupted SIMD state.
function nativeSignal(vm, sys, enter) {
    new BigUint64Array(vm.memory.buffer, Number(vm.lwpContext64()), 28)
        .set(new BigUint64Array(sys.memory.buffer, Number(sys.signalRegisters()), 28));
    vm.signal64(enter);
}

export function deliverSignal(vm, sys, sig, bottom, top, waiting) {
    vm.capture64();
    new BigUint64Array(sys.memory.buffer, Number(sys.signalRegisters()), 28)
        .set(new BigUint64Array(vm.memory.buffer, Number(vm.lwpContext64()), 28));
    const error = sys.deliverSignal64(sig, bottom, top, waiting);
    if (!error) nativeSignal(vm, sys, true);
    return error;
}

// Initial LWP calls on the live kernel path. Return false for unsupported
// operations so the debugger preserves the caller's registers.
export function processCall(vm, sys, args, top, size) {
    const [a, b, c] = args;
    const call = Number(vm.ax());
    switch (call) {
        case 74:
            vm.result32(sys.resourceControl(...args));
            break;
        case 43: // times
            vm.result64(sys.times(a));
            break;
        case 36: // sync: UFS is read-only, volatile writes complete synchronously.
            vm.result32(0);
            break;
        case 13: case 37: case 39: case 55: case 60: case 63: case 82: case 186: case 227: case 229:
            vm.result32(sys.processInfo(call, ...args));
            break;
        case 2: case 23: case 46: case 70: case 91: case 92: case 136: case 141: case 202: case 203:
            vm.result32(sys.methodCred(call, a, b, c));
            break;
        case 207: // pset_info, pset_getloadavg, pset_list
            if (a !== 3 && a !== 5 && a !== 6) return false;
            vm.result32(sys.processInfo(call, ...args));
            break;
        case 152:
        case 184:
        case 188: // processor_info
        case 189: // p_online
            vm.result32(sys.processInfo(call, ...args));
            break;
        case 182: {
            const rc = sys.portCall(...args);
            if (a === 6 && rc === -62) {
                vm.pair32(62n << 32n); // port_getn returns zero events and ETIME
                break;
            }
            if ((a === 5 || (a === 6 && args[4] === 1)) && rc === -11) {
                if (args[5]) return false;
                const frame = sys.deliverChild(0, top - size, top);
                if (frame) {
                    vm.signal32(Number(frame & 0xffffffffn), Number(frame >> 32n));
                    break;
                }
                const from = Number(sys.identity(164));
                const to = sys.waitPort(b, c);
                if (to <= 0) return false;
                // GETN with a minimum of one returns the delivered count.
                // parkError replaces this on close or a bad destination.
                vm.pair32(a === 6 ? 1n : 0n);
                vm.switchLwp(from, to);
                break;
            }
            if (rc < 0) vm.result32(rc);
            else vm.pair32(BigInt(rc));
            break;
        }
        case 201: {
            const op = args[5];
            if ([0, 1, 2, 11, 12].includes(op)) {
                vm.result32(sys.doorControl(op, a, b, c));
                break;
            }
            if (op !== 8 && !(op === 10 && !a && !b && !c)) return false;
            const from = Number(sys.identity(164));
            const to = sys.switchLwp(op === 10 ? 2 : 3);
            if (!to) return false;
            vm.switchLwp(from, to);
            break;
        }
        case 20: case 24: case 47: case 164:
            vm.pair32(sys.identity(call));
            break;
        case 49: // msgsys(MSGIDS)
        case 52: // shmsys(SHMIDS)
        case 53: { // semsys(SEMIDS)
            if (a !== (call === 53 ? 3 : 4)) return false;
            // As in illumos ipc_ids(), an empty namespace only writes the
            // uint_t count. The optional ID buffer is never dereferenced.
            const count = args[3];
            if (count < 0 || count > 0xfffffffc ||
                (vm.bits() === 64 && vm.arg64(3) !== BigInt(count))) {
                vm.result32(-14);
                break;
            }
            let i = 0;
            while (i < 4 && vm.store(count + i, 0) === 0) i++;
            vm.result32(i === 4 ? 0 : -14);
            break;
        }
        case 50:
            if (a !== 41) return false;
            vm.result32(vm.fpstart(b, c, args[3]));
            break;
        case 96: {
            if (!a || a > 0xfffffff0 || vm.load8(a) < 0 || vm.load8(a + 15) < 0) {
                vm.result32(-14);
                break;
            }
            const frame = sys.deliverChild(a, top - size, top);
            if (!frame) {
                const from = Number(sys.identity(164));
                const to = sys.switchLwp(4);
                if (!to) return false;
                vm.switchLwp(from, to);
                break;
            }
            vm.signal32(Number(frame & 0xffffffffn), Number(frame >> 32n));
            break;
        }
        case 97:
            vm.result32(sys.signalCall(call, 0, a, b));
            break;
        case 95: case 98: case 99:
            vm.result32(sys.signalCall(call, a, b, c));
            break;
        case 57: // utssys(UTS_UNAME)
            if (c !== 0) return false;
            vm.result32(sys.oldUname(a));
            break;
        case 135:
            vm.result32(sys.uname32(a));
            break;
        case 77: {
            if (a === 1 || a === 3) {
                vm.result32(sys.unpark(b, a === 3));
                break;
            }
            return false;
        }
        case 159: {
            const id = sys.createLwp(a, b, c);
            if (id > 0 && vm.bits() === 64) {
                const r = new BigUint64Array(sys.memory.buffer, Number(sys.lwpRegs(id)), 28);
                new BigUint64Array(vm.memory.buffer, Number(vm.lwpContext64()), 28).set(r);
                vm.initLwp64(id);
            } else if (id > 0) {
                const r = new Uint32Array(sys.memory.buffer, Number(sys.lwpRegs(id)), 19);
                vm.initLwp(id, r[7], r[14], r[17], r[16], r[4], r[5], r[6], r[8], r[9], r[10], r[11]);
            }
            vm.result32(Math.min(0, id));
            break;
        }
        case 163: // libc probes a retired thread ID before reusing its stack
            if (b) return false;
            vm.result32(sys.lwpRegs(a) ? 0 : -3);
            break;
        case 161:
            vm.result32(sys.suspendLwp(a));
            break;
        case 150: case 162: {
            const rc = sys.continueLwp(a, call === 150);
            vm.result32(rc);
            if (!rc && call === 162) switchThread(vm, sys);
            break;
        }
        case 29: // pause
            if (vm.bits() === 32) {
                const frame = sys.deliverChild(0, top - size, top);
                if (frame) {
                    vm.signal32(Number(frame & 0xffffffffn), Number(frame >> 32n));
                    break;
                }
            }
            // Fall through to a runnable peer when there is no child signal.
        case 144: {
            if (call === 144 && c) return false;
            const from = Number(sys.identity(164));
            const to = sys.switchLwp(4);
            if (!to) return false;
            vm.switchLwp(from, to);
            break;
        }
        case 146:
            vm.result32(0);
            switchThread(vm, sys);
            break;
        case 165:
            vm.pair32(sys.lwpMask(...args));
            break;
        case 100:
            if (a === 1) {
                if (vm.bits() === 64) {
                    const error = sys.restoreContext64(b);
                    if (error === -48) return false;
                    if (error) vm.result32(error);
                    else nativeSignal(vm, sys, false);
                    break;
                }
                const ptr = Number(sys.restoreContext32(b));
                if (ptr < 0) {
                    vm.result32(ptr);
                    break;
                }
                const r = new Uint32Array(sys.memory.buffer, ptr, 20);
                vm.resume32(r[14], r[17], r[16], r[4], r[5], r[6], r[8], r[9], r[10], r[11], r[19]);
                break;
            }
            if (![0, 2, 3].includes(a)) return false;
            vm.result32((vm.bits() === 64 ? sys.context64 : sys.context32)(a, b, top - size, top));
            break;
        case 105:
            vm.result32(sys.loadAverage(a, b));
            break;
        case 181: // rusagesys, prstat falls back to psinfo
            vm.result32(-48);
            break;
        case 107: {
            const frame = vm.bits() === 32 && sys.deliverUser?.(top - size, top);
            if (frame) vm.signal32(Number(frame & 0xffffffffn), Number(frame >> 32n));
            else vm.result32(sys.wait32(...args));
            break;
        }
        case 117:
            vm.result32(vm.unmap32(a, b));
            break;
        case 116:
            vm.result32(vm.protect32(a, b, c));
            break;
        case 126:
            vm.result32(random(vm, a, b, c));
            break;
        case 128:
        case 220:
            vm.result32(sys.setLimit(a, b, size, call === 220 || vm.bits() === 64));
            break;
        case 221:
            vm.result32(sys.wideLimit(a, b, size));
            break;
        case 129:
            if (vm.bits() === 64) {
                vm.result32(sys.wideLimit(a, b, size));
                break;
            }
            if (a === 5) {
                vm.result32(sys.fileLimit(b));
                break;
            }
            if (a !== 3 && a !== 4) return false;
            vm.result32(sys.stackLimit(b, a === 4 ? 0 : size));
            break;
        case 166:
            if (a !== 0) return false;
            vm.result32(vm.bits() === 64 ? vm.private64(b, vm.arg64(2)) : vm.private32(b, c));
            break;
        case 254:
            vm.result32(vm.uucopy(a, b, c));
            break;
        case 112: // no user scheduling classes yet
        case 151: // corectl has no crash dump backend
        case 247: // sockconfig requires sockfs and socket modules
            vm.result32(-48);
            break;
        case 206: {
            // Between mmapobj and the linker. The old page at 0x50000000
            // overlapped anonymous thread stacks in large task queues.
            const base = 0xc0000000;
            if (!vm.resident(base, 4096) && !vm.map(BigInt(base), 6)) vm.result32(-12);
            else {
                const address = sys.schedPage(base);
                const offset = (address >>> 0) - base;
                if (offset >= 0 && offset < 4096) vm.result64(BigInt(base + offset));
                else vm.result32(address);
            }
            break;
        }
        case 168:
            if (b) return false;
            vm.result32(sys.lwpMutex(a, 0, 1));
            break;
        case 210: // lwp_mutex_timedlock, untimed variant
        case 170: { // lwp_cond_wait, without the schedctl parking protocol
            if (call === 210 ? b : args[3]) return false;
            const from = Number(sys.identity(164));
            const to = call === 210 ? sys.lwpMutex(a, c, 0) : sys.condWait(a, b, c);
            if (to === -45 || to === -48) return false; // deadlock or unsupported mutex
            vm.result32(Math.min(0, to));
            if (to > 0) vm.switchLwp(from, to);
            break;
        }
        case 171: case 172:
            vm.result32(sys.broadcast(a, call === 171));
            break;
        default:
            return false;
    }
    return true;
}

export function random(vm, ptr, len, flags) {
    if (flags & ~3) return -22;
    len = Math.min(len, flags & 2 ? 1024 : 0x7fffffff);
    for (let offset = 0; offset < len;) {
        const bytes = crypto.getRandomValues(new Uint8Array(Math.min(len - offset, 4096)));
        for (const b of bytes) {
            if (ptr > 0xffffffff || vm.store(ptr++, b) < 0) return -14;
            offset++;
        }
    }
    return len;
}

function switchThread(vm, sys) {
    const from = Number(sys.identity(164));
    const to = sys.switchLwp(0);
    if (to) vm.switchLwp(from, to);
}

// Keep exactly one outstanding read while background jobs get turns.
// A timer can wake the dispatcher without consuming that console line.
// Avoid racing an ever growing list of promises against a single prompt.
export class PendingLine {
    #ready = false;
    #wake;
    #value;
    #error;

    constructor(line) {
        Promise.resolve(line).then(value => {
            this.#value = value;
        }, error => {
            this.#error = error;
        }).then(() => {
            this.#ready = true;
            this.#wake?.();
        });
    }

    async wait(ns) {
        if (!this.#ready) await new Promise(resolve => {
            const timer = ns == null ? undefined : setTimeout(resolve,
                Math.max(0, Math.min(0x7fffffff, Math.ceil(Number(ns) / 1e6))));
            this.#wake = () => {
                clearTimeout(timer);
                resolve();
            };
        });
        this.#wake = undefined;
        if (this.#error) throw this.#error;
        return this.#ready;
    }

    // Wake the scheduler while preserving the pending input promise.
    wake() { this.#wake?.(); }

    get value() { return this.#value; }
}
