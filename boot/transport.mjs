// Synchronous operations match boot/tcp.c. Sleep only after the guest
// syscall has returned to JS. Never hold a wasm view across that wait.
export function transport(net, memory, op, id, ptr, size) {
    if (!op) return Number(Boolean(net));
    if (!net) return -128;
    if (op === 8) {
        // boot/dns.c owns a NUL-terminated 254-byte slot per issued address.
        const slot = new Uint8Array(memory.buffer, Number(ptr), 254);
        return net.open(id, new TextDecoder().decode(slot.subarray(0, slot.indexOf(0))), size);
    }
    const bytes = new Uint8Array(memory.buffer, Number(ptr), size);
    switch (op) {
        case 1: return net.open(id, bytes.subarray(4, 8).join('.'), bytes[2] * 256 + bytes[3]);
        case 2: return net.send(id, bytes);
        case 3: return net.recv(id, bytes, true);
        case 4: return net.recv(id, bytes);
        case 5: return net.events(id);
        case 6: return net.error(id);
        case 7: net.close(id); return 0;
        default: return -22;
    }
}

export const tcpWait = -4096;

// pollsys supplies a relative ILP32 or LP64 timespec. Preserve its deadline
// across unrelated stream events. Keep an upper bound on unattended waits.
function timeout(vm, wide, address) {
    if (!address) return 15000;
    const bytes = new Uint8Array(wide ? 16 : 8);
    for (let i = 0; i < bytes.length; i++) {
        const b = vm.load8(address + i);
        if (b < 0) return -14;
        bytes[i] = b;
    }
    const view = new DataView(bytes.buffer);
    const seconds = wide ? Number(view.getBigInt64(0, true)) : view.getInt32(0, true);
    const ns = wide ? Number(view.getBigInt64(8, true)) : view.getInt32(4, true);
    if (seconds < 0 || ns < 0 || ns >= 1e9) return -22;
    return Math.min(15000, seconds * 1000 + Math.ceil(ns / 1e6));
}

export async function retryStream(runtime, invoke, poll, timespec, wide) {
    const ms = timeout(runtime.vm, wide, poll && timespec);
    if (ms <= 0) return ms;
    const deadline = performance.now() + ms;
    for (;;) {
        const remaining = deadline - performance.now();
        if (runtime.interrupted) return -4;
        if (remaining <= 0) return poll ? 0 : -145;
        await runtime.network.wait(Math.min(remaining, 250));
        const rc = invoke();
        if (rc !== tcpWait) return rc;
    }
}
