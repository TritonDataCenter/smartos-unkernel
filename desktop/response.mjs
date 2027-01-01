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
    const data = chunked ? unchunk(raw) : raw;
    if (type === 'image/png') {
        // The sandbox only receives self-contained raster data. Limit the
        // decoded dimensions as well as the already bounded wire size.
        const signature = [137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82];
        if (data.length < 33 || !signature.every((b, i) => data[i] === b))
            throw Error('Invalid PNG header.');
        const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
        const width = view.getUint32(16), height = view.getUint32(20);
        if (!width || !height || width > 2048 || height > 2048)
            throw Error('PNG dimensions must be between 1 and 2048 pixels.');
        let text = '';
        for (let i = 0; i < data.length; i += 8192)
            text += String.fromCharCode(...data.subarray(i, i + 8192));
        return {status, png: 'data:image/png;base64,' + btoa(text)};
    }
    if (type === 'text/css') {
        if (data.length > 65536) throw Error('Guest stylesheet exceeds 64 KiB.');
        return {status, body: decoder.decode(data), css: true};
    }
    if (type && !['text/html', 'text/plain', 'application/json'].includes(type))
        throw Error('Only PNG, HTML, CSS, plain text and JSON can be displayed.');
    const body = decoder.decode(data);
    return {status, body, html: type === 'text/html'};
}
