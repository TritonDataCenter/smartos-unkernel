"""Copy a batch to one shell in a disposable browser. No disk or relay."""
import os
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread

from playwright.sync_api import expect, sync_playwright


def choose(page, paths):
    with page.expect_file_chooser() as picker:
        page.locator('#pickFiles').click()
    picker.value.set_files(paths)


def exercise(page, root):
    command = page.locator('#command')
    page.locator('#storage').click()
    expect(page.locator('#pickFiles')).to_be_hidden()
    page.locator('#done').click()
    page.locator('input[type=file]').set_input_files(Path(os.environ['PI']).resolve(strict=True))
    expect(command).to_be_focused(timeout=60000)
    page.locator('#storage').click()
    invalid = root / 'bad name'
    invalid.write_text('bad')
    choose(page, [invalid])
    page.locator('#copyFiles').click()
    expect(page.locator('#fileStatus')).to_contain_text('File names')
    first, second = root / 'sample.txt', root / 'data.bin'
    first.write_text('hello guest\n')
    second.write_bytes(bytes(range(256)) * 2048)
    choose(page, [first])
    page.locator('#close').click()
    page.locator('#storage').click()
    expect(page.locator('#copyFiles')).to_be_disabled()
    choose(page, [first, second])
    page.locator('#copyFiles').click()
    expect(page.locator('#steps')).to_contain_text('Copied to /var/tmp', timeout=60000)
    expect(command).to_be_focused(timeout=60000)
    command.fill('cat /var/tmp/sample.txt && wc -c /var/tmp/data.bin')
    command.press('Enter')
    output = page.locator('#output')
    expect(output).to_contain_text('hello guest', timeout=20000)
    expect(output).to_contain_text('524288', timeout=20000)
    expect(command).to_be_enabled()
    command.fill('mkdir /var/tmp/folder && cp /var/tmp/data.bin /var/tmp/out.bin && '
                 'dd if=/dev/zero of=/var/tmp/large bs=1 count=1 seek=8388608')
    command.press('Enter')
    expect(command).to_be_enabled(timeout=20000)
    page.locator('#storage').click()
    name = page.locator('#guestFile')
    link = page.locator('#saveFile')
    for bad, reason in [('../escape', 'File names'), ('missing', 'not found'), ('folder', 'regular file'), ('large', '8 MiB')]:
        name.fill(bad)
        page.locator('#prepareFile').click()
        expect(page.locator('#saveStatus')).to_contain_text(reason)
        expect(link).to_be_hidden()
    name.fill('out.bin')
    page.locator('#prepareFile').click()
    with page.expect_download() as download:
        link.click()
    assert download.value.suggested_filename == 'out.bin'
    assert download.value.path().read_bytes() == second.read_bytes()
    name.fill('next.bin')
    expect(link).to_be_hidden()
    page.locator('#close').click()
    page.locator('#restart').click()
    expect(command).to_be_focused(timeout=60000)
    command.fill('ls /var/tmp/sample.txt')
    command.press('Enter')
    expect(output).to_contain_text('No such file', timeout=20000)


handler = partial(SimpleHTTPRequestHandler, directory='build/site')
with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server, sync_playwright() as pw:
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        browser = pw[os.getenv('BROWSER', 'chromium')].launch()
        page = browser.new_page(viewport={'width': 375, 'height': 740})
        errors = []
        page.on('pageerror', lambda e: errors.append(str(e)))
        page.goto(os.environ.get('SITE', f'http://127.0.0.1:{server.server_port}/'))
        with TemporaryDirectory() as folder:
            exercise(page, Path(folder))
        assert not errors, errors
        print(browser.version, 'verified file selection, copy, binary download and restart')
        browser.close()
    finally:
        server.shutdown()
