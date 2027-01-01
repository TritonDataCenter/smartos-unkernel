// Count wire bytes before decoding UTF-8. A chunk can end mid-character.
function line(bytes, start) {
    const end = bytes.indexOf(13, start);
    if (end < start || bytes[end + 1] !== 10 || end - start > 8192)
        throw Error('Expected an HTTP response with CRLF headers.');
    return end;
}

function unchunk(bytes) {
    const body = new Uint8Array(bytes.length);
    let pos = 0, used = 0;
    for (;;) {
        const end = line(bytes, pos);
        const digits = new TextDecoder().decode(bytes.subarray(pos, end));
        if (!/^[a-fA-F0-9]{1,8}$/.test(digits)) throw Error('Invalid HTTP chunk size.');
        const size = parseInt(digits, 16);
        pos = end + 2;
        if (bytes[pos + size] !== 13 || bytes[pos + size + 1] !== 10)
            throw Error('Incomplete HTTP chunk or unsupported trailers.');
        if (!size) {
            if (pos + 2 !== bytes.length) throw Error('Extra data after HTTP response.');
            return body.subarray(0, used);
        }
        body.set(bytes.subarray(pos, pos + size), used);
        used += size;
        pos += size + 2;
    }
}

export function parse(bytes) {
    const decoder = new TextDecoder('utf-8', {fatal:true});
    let pos = 0;
    function next() {
        const end = line(bytes, pos);
        if (end > 16384) throw Error('HTTP headers exceed 16 KiB.');
        const text = decoder.decode(bytes.subarray(pos, end));
        pos = end + 2;
        return text;
    }
    const status = next();
    if (!/^HTTP\/1\.[01] [1-5]\d\d(?: [ -~]*)?$/.test(status))
        throw Error('Expected an HTTP/1.x response.');
    let type, length, chunked = false;
    for (let field; (field = next()); ) {
        const i = field.indexOf(':');
        if (i <= 0 || /[\r\n]/.test(field)) throw Error('Invalid HTTP headers.');
        const name = field.slice(0, i).trim().toLowerCase();
        const value = field.slice(i + 1).trim().toLowerCase();
        if (name === 'content-encoding' && value !== 'identity')
            throw Error('Send an uncompressed response.');
        if (name === 'content-type') type = value.split(';')[0].trim();
        if (name === 'transfer-encoding') {
            if (chunked || value !== 'chunked') throw Error('Unsupported HTTP transfer encoding.');
            chunked = true;
        }
        if (name === 'content-length') {
            if (length !== undefined || !/^\d+$/.test(value)) throw Error('Invalid Content-Length.');
            length = Number(value);
        }
    }
    const raw = bytes.subarray(pos);
    if (length !== undefined && (chunked || length !== raw.length))
        throw Error('Incomplete HTTP response.');
    if (type && !['text/html', 'text/plain', 'application/json'].includes(type))
        throw Error('Only HTML, plain text and JSON can be displayed.');
    const body = decoder.decode(chunked ? unchunk(raw) : raw);
    return {status, body, html: type === 'text/html'};
}
