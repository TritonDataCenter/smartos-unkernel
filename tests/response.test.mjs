import test from 'node:test';
import assert from 'node:assert/strict';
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
