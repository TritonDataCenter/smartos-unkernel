"""Exercise the public range image in a new browser profile after make site."""
import os
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from threading import Thread
from playwright.sync_api import expect, sync_playwright


def check(page):
    ranges, errors = [], []
    page.on('pageerror', lambda err: errors.append(str(err)))
    def record(response):
        if '/boot/hashes/' in response.url:
            if not response.url.endswith('.mjs') or 'javascript' not in response.headers.get('content-type', ''):
                errors.append('Invalid module media type ' + response.url)
        if 'manta.mnx.io' in response.url:
            ranges.append((response.status, int(response.headers.get('content-length', '0'))))
    page.on('response', record)
    page.goto(os.environ.get('SITE', f'http://127.0.0.1:{server.server_port}/'))
    cmd = page.locator('#command')
    start = page.evaluate('performance.now()')
    page.locator('#quick').click()
    expect(cmd).to_be_focused(timeout=45000)
    print('Prompt in', round(page.evaluate('performance.now()') - start), 'ms', ranges)
    assert not errors, errors
    assert ranges == [(206, 5847814)], ranges

    def run(line, result):
        output = page.locator('#output')
        print('Running', line)
        pos = len(output.text_content())
        cmd.fill(line + '; echo status=$?')
        cmd.press('Enter')
        expect(cmd).to_be_enabled(timeout=45000)
        data = output.text_content()[pos:]
        print(data[-200:], len(ranges))
        assert result in data and 'status=0' in data, data[-300:]

    run('uname -s', 'SunOS')
    run('ls -la', 'usr.lgz')
    run('dd if=/usr.lgz of=/tmp/check bs=4096 iseek=8192 count=2 && wc -c < /tmp/check', '8192')
    assert len(ranges) > 1 and all(s == 206 for s, _ in ranges), ranges
    count = len(ranges)
    run('dd if=/usr.lgz of=/tmp/again bs=4096 iseek=8192 count=2 && cmp /tmp/again /tmp/check', '2+0')
    assert len(ranges) == count and not errors, (ranges, errors)
    print('Verified range reads and reuse', ranges)


handler = partial(SimpleHTTPRequestHandler, directory='build/site')
with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server, sync_playwright() as pw:
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        browser = pw[os.environ.get('BROWSER', 'chromium')].launch()
        check(browser.new_page(viewport={'width': 375, 'height': 740}))
        browser.close()
    finally:
        server.shutdown()
