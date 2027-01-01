// Wisp v1 TCP for a single guest worker. CONNECT has no acknowledgement.
// A failed connection arrives as CLOSE and becomes a pending socket error.
const CONNECT = 1, DATA = 2, CONTINUE = 3, CLOSE = 4;
const STREAMS = 16, FRAME = 65536, HIGH = 512 * 1024, MIB = 1024 * 1024;
const MIN_RING = 256 * 1024, MAX_RING = 8 * MIB, TOTAL = 16 * MIB;
const EAGAIN = 11, EINVAL = 22, ENETDOWN = 127, ECONNRESET = 131,
    ENOBUFS = 132, ENOTCONN = 134;
const reasons = new Map([
    [2, 0], [0x41, EINVAL], [0x42, 148], [0x43, 145], [0x44, 146],
    [0x47, 145], [0x48, 13], [0x49, ENOBUFS]
]);

export function validateWispUrl(url) {
    if (typeof url !== 'string' || !/^wss?:\/\/[^/]/i.test(url) || /[?#@\\\s]/.test(url))
        throw new TypeError('Wisp URLs cannot contain credentials, whitespace, queries or fragments');
    const u = new URL(url);
    const local = ['localhost', '127.0.0.1', '[::1]'].includes(u.hostname);
    const plain = globalThis.location?.protocol === 'http:' ||
        (!globalThis.location && globalThis.process?.versions?.node);
    if (u.username || u.password ||
        !(u.protocol === 'wss:' || (u.protocol === 'ws:' && local && plain)))
        throw new TypeError('Use wss:// or local ws:// without credentials or fragments');
    return u.href;
}

function packet(type, id, length) {
    const bytes = new Uint8Array(5 + length);
    bytes[0] = type;
    new DataView(bytes.buffer).setUint32(1, id, true);
    return bytes;
}

// Wisp has no server-to-client flow control. A byte ring bounds both
// storage and bookkeeping even for a stream of single-byte messages.
// Wisp v1 has no server-to-client flow control. Let a busy stream
// absorb a burst while reserving space for every other descriptor.
function enqueue(streams, s, bytes) {
    const needed = s.length + bytes.length;
    if (needed > (s.ring?.length ?? 0)) {
        let size = s.ring?.length ?? MIN_RING;
        while (size < needed) size *= 2;
        if (size > MAX_RING || size * streams.size > TOTAL) return false;
        let reserved = (STREAMS - streams.size) * MIN_RING;
        for (const peer of streams.values())
            if (peer !== s) reserved += peer.ring?.length ?? MIN_RING;
        if (reserved + size > TOTAL) return false;
        const ring = new Uint8Array(size);
        if (s.length) {
            const first = Math.min(s.length, s.ring.length - s.head);
            ring.set(s.ring.subarray(s.head, s.head + first));
            ring.set(s.ring.subarray(0, s.length - first), first);
        }
        s.ring = ring;
        s.head = 0;
    }
    const tail = (s.head + s.length) % s.ring.length;
    const first = Math.min(bytes.length, s.ring.length - tail);
    s.ring.set(bytes.subarray(0, first), tail);
    s.ring.set(bytes.subarray(first));
    s.length += bytes.length;
    return true;
}

export function wisp(url, status = () => {}) {
    const relay = validateWispUrl(url);
    const streams = new Map(), active = new Map(), waiting = new Set();
    let socket, handshake, resolveReady, rejectReady, timeout, drain;
    let online = false, stopped = false, initialCredit = 0, next = 1;

    function notify() {
        for (const finish of waiting) finish(true);
    }

    function finishStream(s, error) {
        active.delete(s.wire);
        s.done = true;
        s.error = error;
        notify();
    }

    function stop(reason) {
        if (stopped) return;
        const disconnected = online && reason !== 'Wisp closed';
        stopped = true;
        online = false;
        clearTimeout(timeout);
        clearInterval(drain);
        if (socket) {
            socket.onmessage = socket.onerror = socket.onclose = null;
            socket.close();
        }
        for (const s of active.values()) finishStream(s, ECONNRESET);
        notify();
        rejectReady?.(new Error(reason));
        if (disconnected) status('Wisp disconnected');
    }

    function transmit(frame) {
        if (socket.readyState === 1) {
            try {
                socket.send(frame);
                return true;
            } catch { /* The connection failed between the check and send. */ }
        }
        stop('Wisp disconnected');
        return false;
    }

    function drop(s, reason) {
        const close = packet(CLOSE, s.wire, 1);
        close[5] = reason;
        transmit(close);
    }

    function message({data}) {
        if (!(data instanceof ArrayBuffer) || data.byteLength < 5 || data.byteLength > FRAME + 5)
            return stop('Invalid Wisp packet');
        const view = new DataView(data);
        const type = view.getUint8(0), wire = view.getUint32(1, true);
        const size = data.byteLength - 5;
        if (!online) {
            if (wire || type !== CONTINUE || size !== 4)
                return stop('Invalid Wisp handshake');
            initialCredit = view.getUint32(5, true);
            clearTimeout(timeout);
            online = true;
            resolveReady();
            return;
        }
        const s = active.get(wire);
        if (!s) return; // A reply can cross a local CLOSE.
        if (type === DATA && size) {
            if (!enqueue(streams, s, new Uint8Array(data, 5))) {
                finishStream(s, ENOBUFS);
                return drop(s, 3);
            }
        } else if (type === CONTINUE && size === 4) {
            s.credit = view.getUint32(5, true);
        } else if (type === CLOSE && size === 1) {
            return finishStream(s, reasons.get(view.getUint8(5)) ?? ECONNRESET);
        } else if (type !== DATA) {
            return stop('Invalid Wisp packet');
        }
        notify();
    }

    function ready() {
        if (stopped) return Promise.reject(new Error('Wisp closed'));
        handshake ??= new Promise((resolve, reject) => {
            resolveReady = resolve;
            rejectReady = reject;
            timeout = setTimeout(() => stop('Wisp handshake timed out'), 10000);
            try {
                socket = new WebSocket(relay);
                socket.binaryType = 'arraybuffer';
                socket.onerror = socket.onclose = () => stop('Wisp disconnected');
                socket.onmessage = message;
            } catch {
                stop('Cannot open Wisp connection');
            }
        });
        return handshake;
    }

    // WebSocket has no drain event. Only sample while backpressure is active.
    function writable() {
        if (socket.bufferedAmount < HIGH) return true;
        drain ??= setInterval(() => {
            if (socket.bufferedAmount >= HIGH) return;
            clearInterval(drain);
            drain = undefined;
            notify();
        }, 20);
        return false;
    }

    function open(id, host, port) {
        if (!online) return -ENETDOWN;
        if (streams.has(id)) return -133;
        if (streams.size >= STREAMS || next > 0xffffffff) return -ENOBUFS;
        if (!Number.isInteger(port) || port < 1 || port > 65535 ||
            typeof host !== 'string' || !/^[a-zA-Z0-9.:-]{1,253}$/.test(host))
            return -EINVAL;
        if (!writable()) return -EAGAIN;
        const wire = next++;
        const frame = packet(CONNECT, wire, 3 + host.length);
        frame[5] = 1; // TCP
        new DataView(frame.buffer).setUint16(6, port, true);
        frame.set(new TextEncoder().encode(host), 8);
        if (!transmit(frame)) return -ECONNRESET;
        const s = {wire, credit: initialCredit, head: 0, length: 0, error: 0, done: false};
        streams.set(id, s);
        active.set(wire, s);
        return 0;
    }

    function send(id, bytes) {
        const s = streams.get(id);
        if (!s) return -ENOTCONN;
        if (s.done) return -(s.error || 32);
        if (!bytes.length) return 0;
        if (!s.credit || !writable()) return -EAGAIN;
        const n = Math.min(bytes.length, FRAME - 5);
        const frame = packet(DATA, s.wire, n);
        frame.set(bytes.subarray(0, n), 5);
        if (!transmit(frame)) return -ECONNRESET;
        s.credit--;
        return n;
    }

    function recv(id, dst, peek = false) {
        const s = streams.get(id);
        if (!s) return -ENOTCONN;
        if (!dst.length) return 0;
        if (!s.length) return s.error ? -s.error : s.done ? 0 : -EAGAIN;
        const n = Math.min(dst.length, s.length);
        const first = Math.min(n, s.ring.length - s.head);
        dst.set(s.ring.subarray(s.head, s.head + first));
        dst.set(s.ring.subarray(0, n - first), first);
        if (!peek) {
            s.head = (s.head + n) % s.ring.length;
            s.length -= n;
            if (!s.length && s.ring.length > MIB) s.ring = undefined;
        }
        return n;
    }

    function events(id) {
        const s = streams.get(id);
        if (!s) return 8 | 16;
        if (s.done) return 1 | 16 | (s.error ? 8 : 0);
        return (s.length ? 1 : 0) | (s.credit && writable() ? 4 : 0);
    }

    function error(id) {
        const s = streams.get(id);
        if (!s) return ENOTCONN;
        const errno = s.error;
        s.error = 0;
        return errno;
    }

    function close(id) {
        const s = streams.get(id);
        if (!s) return;
        streams.delete(id);
        if (!s.done) {
            finishStream(s, 0);
            drop(s, 2);
        }
    }

    function shutdown() {
        stop('Wisp closed');
        streams.clear();
    }

    function wait(ms) {
        if (stopped || ms === 0 || waiting.size >= STREAMS) return Promise.resolve(false);
        return new Promise(resolve => {
            let timer;
            function finish(result) {
                waiting.delete(finish);
                clearTimeout(timer);
                resolve(result);
            }
            waiting.add(finish);
            if (ms >= 0 && Number.isFinite(ms))
                timer = setTimeout(() => finish(false), Math.min(ms, 0x7fffffff));
        });
    }

    return {ready, open, send, recv, events, error, close, shutdown, wait};
}
