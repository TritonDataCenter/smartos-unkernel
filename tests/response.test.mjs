import test from 'node:test';
import assert from 'node:assert/strict';
import {staticStyles} from '../desktop/document.mjs';
import {parse} from '../desktop/response.mjs';

const encode = text => new TextEncoder().encode(text);
const header = 'HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n';
const chunked = body => parse(encode(header + '\r\n' + body));

test('HTTP framing counts bytes even when a chunk splits a UTF-8 character', () => {
    const raw = Uint8Array.from([...encode(header + 'Content-Type: application/json\r\n\r\n2\r\n"'),
        0xc3, ...encode('\r\n2\r\n'), 0xa9, ...encode('"\r\n0\r\n\r\n')]);
    assert.deepEqual(parse(raw), {status: 'HTTP/1.1 200 OK', body: '"é"', html: false});
    assert.equal(chunked('0\r\n\r\n').body, '');
    assert.equal(parse(encode('HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\né')).body, 'é');
});

test('reject truncated and ambiguous HTTP replies', () => {
    for (const body of ['2\r\nx\r\n', '0\r\n', '1\r\nx\r\n', 'z\r\n', '0\r\n\r\nextra'])
        assert.throws(() => chunked(body));
    for (const field of ['Content-Length: 5', 'Content-Encoding: gzip',
        'Transfer-Encoding: chunked', 'Content-Type: application/javascript'])
        assert.throws(() => parse(encode(header + field + '\r\n\r\n0\r\n\r\n')));
});

test('the guest browser accepts bounded PNGs and refuses oversized or mislabeled data', () => {
    const response = body => parse(Buffer.concat([
        encode('HTTP/1.0 200 OK\r\nContent-Type: image/png\r\n\r\n'), body
    ]));
    const png = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=', 'base64');
    assert.equal(response(png).png, 'data:image/png;base64,' + png.toString('base64'));
    assert.throws(() => response(encode('<svg/>')), /Invalid PNG/);
    png.writeUInt32BE(2049, 16);
    assert.throws(() => response(png), /dimensions/);
    png.writeUInt32BE(0, 16);
    assert.throws(() => response(png), /dimensions/);
});

test('guest styles retain literal tag formatting and discard external resources', () => {
    const sheet = css => parse(encode('HTTP/1.1 200 OK\r\nContent-Type: text/css; charset=UTF-8\r\n\r\n' + css));
    assert.throws(() => sheet('a'.repeat(65537)), /64 KiB/);
    const css = sheet('H1 {color: #aBC; font-style: italic; background: url(/never-fetch)}' +
        'p {color:var(--bad); font-weight:bold} body{font-family:monospace}' +
        '.form {text-align:center} h2{color:#000</style>} @import url(example);');
    assert.equal(css.css, true);
    assert.equal(staticStyles(css.body), 'h1{color:#abc;font-style:italic}p{font-weight:bold}body{font-family:monospace}');
});
