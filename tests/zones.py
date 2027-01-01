"""Run with PI set to the trusted public release after make site.
Use a disposable browser profile and never operate on a populated disk.
"""
import os
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread

from playwright.sync_api import expect, sync_playwright


def boot(context, url):
    page = context.new_page()
    page.goto(url)
    page.locator('#storage').click()
    raw = bool(os.environ.get('RAW'))
    page.locator('#dataDisk' if raw else '#zfsDisk').check()
    page.locator('#done').click()
    page.locator('input[type=file]').set_input_files(Path(os.environ['PI']).resolve(strict=True))
    expect(page.locator('#command')).to_be_focused(timeout=90000)
    expect(page.locator('#steps')).to_contain_text(('Raw' if raw else 'ZFS') + ' disk attached at /dev/dsk/c0t0d0')
    return page


def command(page, line, success=True):
    entry = page.locator('#command')
    out = page.locator('#output')
    start = len(out.text_content())
    entry.fill(line + '; print result=$?')
    entry.press('Enter')
    expect(entry).to_be_enabled(timeout=120000)
    data = out.text_content()[start:].split('\n', 1)[1]
    print(line, data[:420])
    result = data.split('result=')[-1].splitlines()[0]
    assert result.isdigit() and ((int(result) == 0) == success), data[-500:]
    return data


def check_pool(page):
    status = command(page, 'zpool status')
    assert 'pool: zones' in status and 'state: ONLINE' in status and 'c0t0d0' in status
    assert 'zones' in command(page, 'zfs list')
    assert '/zones' in command(page, 'zfs get -H -o value mountpoint zones')
    assert 'zones' in command(page, 'df -k /zones')
    assert '/zones' in command(page, 'cd /zones && pwd && cd /')


handler = partial(SimpleHTTPRequestHandler, directory='build/site')
with TemporaryDirectory() as profile, ThreadingHTTPServer(('127.0.0.1', 0), handler) as server, sync_playwright() as pw:
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        url = os.environ.get('SITE', f'http://127.0.0.1:{server.server_port}/')
        engine = pw[os.environ.get('BROWSER','chromium')]
        context = engine.launch_persistent_context(profile)
        page = boot(context, url)
        expect(page.locator('#diskStatus')).to_contain_text('· 0 bytes stored')
        assert 'c0t0d0' in command(page, 'ls -l /dev/dsk')
        command(page, 'zpool create zones c0t0d0')
        check_pool(page)
        command(page, 'print first > /zones/note')
        command(page, 'print second >> /zones/note')
        assert 'first\nsecond\n' in command(page, 'cat /zones/note')
        command(page, 'print short > /zones/note')
        command(page, 'cp /usr/bin/cmp /zones/binary')
        command(page, 'cmp /zones/binary /usr/bin/cmp')
        command(page, 'zpool create zones c0t0d0', success=False)
        context.close()
        context = engine.launch_persistent_context(profile)
        page = boot(context, url)
        check_pool(page)
        assert 'short\nresult=0' in command(page, 'cat /zones/note')
        assert 'binary' in command(page, 'ls -la /zones')
        command(page, 'cmp /zones/binary /usr/bin/cmp')
        print('Verified stock pool creation and mounted files after cold restart')
        context.close()
    finally:
        server.shutdown()
