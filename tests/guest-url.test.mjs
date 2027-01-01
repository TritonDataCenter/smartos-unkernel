import test from 'node:test';
import assert from 'node:assert/strict';
import {guestURL, jsonBody, Visits} from '../desktop/guest-url.mjs';

test('guest links stay on the current loopback port', () => {
    const base = guestURL('localhost:8080/pages/index');
    assert.equal(base.href, 'http://127.0.0.1:8080/pages/index');
    assert.equal(guestURL('../test?q=a b', base).href, 'http://127.0.0.1:8080/test?q=a%20b');
    for (const invalid of ['http://example.org', 'http://localhost:9000/', '//localhost:8080',
        'https://localhost:8080', 'http://u:p@localhost:8080', '/bad\r\nX: y', 'javascript:alert(1)',
        '/\\other', 'file:///x', '#', 'data:text/html,x', '/' + 'a'.repeat(2048)])
        assert.equal(guestURL(invalid, base), undefined, invalid);
    assert.equal(guestURL('localhost:0'), undefined);
    assert.equal(guestURL('127.0.0.1:65536'), undefined);
});

test('guest history bounds entries, coalesces refreshes and replaces the forward branch', () => {
    const list = new Visits();
    for (let n = 0; n < 40; n++) list.add(guestURL('localhost/' + n));
    assert.equal(list.at(-31).pathname, '/8');
    assert.equal(list.at(-32), undefined);
    list.move(-1);
    list.add(list.current);
    assert.equal(list.at(1).pathname, '/39');
    list.add(guestURL('localhost/other'));
    assert.equal(list.at(1), undefined);
    assert.equal(list.at(-1).pathname, '/38');
});

test('JSON POST validates the UTF-8 byte count without reserializing the value', () => {
    const source = ' \n{"id":9007199254740993,"name":"café"} ';
    assert.equal(new TextDecoder().decode(jsonBody(source)), source);
    assert.equal(jsonBody('"' + 'é'.repeat(4095) + '"').length, 8192);
    for (const bad of ['"' + 'é'.repeat(4096) + '"', ' '.repeat(8192) + '0',
        '', '  ', undefined, null, false, '{}{}', '{', '"a\r\nb"'])
        assert.equal(jsonBody(bad), undefined);
});
