// These URLs address the guest worker. Never pass one to a host fetch or frame.
export function guestURL(raw, base) {
    if (!raw || raw.length > 4096 || /[\x00-\x1f\x7f\\]/.test(raw) ||
        raw.startsWith('//') || raw.includes('#')) return;
    const local = /^(?:localhost|127\.0\.0\.1)(?::\d+)?(?:[/?]|$)/i;
    if (!base && local.test(raw)) raw = 'http://' + raw;
    let url;
    try { url = new URL(raw, base); } catch { return; }
    if (url.protocol !== 'http:' || url.username || url.password ||
        !['localhost', '127.0.0.1'].includes(url.hostname) || url.port === '0') return;
    url.hostname = '127.0.0.1';
    if (base && url.origin !== base.origin) return;
    const target = url.pathname + url.search;
    if (target.startsWith('//') || target.length > 2048) return;
    return url;
}

// Preserve the supplied JSON bytes, including large integers and whitespace.
export function jsonBody(text) {
    if (typeof text !== 'string' || text.length > 8192) return;
    const bytes = new TextEncoder().encode(text);
    if (bytes.length > 8192) return;
    try { JSON.parse(text); } catch { return; }
    return bytes;
}

export class Visits {
    #urls = [];
    #cursor = -1;
    get current() { return this.#urls[this.#cursor]; }
    at(offset) { return this.#urls[this.#cursor + offset]; }
    move(offset) {
        if (this.at(offset)) this.#cursor += offset;
    }
    add(url) {
        if (this.current?.href === url.href) return;
        this.#urls.splice(this.#cursor + 1, Infinity, url);
        if (this.#urls.length > 32) this.#urls.shift();
        this.#cursor = this.#urls.length - 1;
    }
}
