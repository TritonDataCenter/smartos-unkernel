"""Import pinned base-64-lts through a local-only Wisp fixture in Chromium."""
import hashlib
import json
import os
import struct
import time
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread

from playwright.sync_api import expect, sync_playwright
from websockets.sync.server import serve

UUID = '2f1dc911-6401-4fa4-8e9d-67ea2e39c271'
SHA1 = 'df1c4fc32c6fc13d1da10b392aafd5f6f934e71d'
PATH = f'/images/{UUID}'
SNAPSHOT = f'zones/{UUID}@final'


def image_source(manifest, dataset, requests):
    """Only two fixed responses. Never open a connection on behalf of a client."""
    def handle(socket):
        socket.send(struct.pack('<BII', 3, 0, 16))
        streams = {}
        for packet in socket:
            kind, stream = struct.unpack('<BI', packet[:5])
            if kind == 1:
                assert packet[5:] == b'\x01\x90\x1fimages.example.test'
                streams[stream] = b''
            elif kind == 2:
                streams[stream] += packet[5:]
                assert len(streams[stream]) <= 16384
                if not streams[stream].endswith(b'\r\n\r\n'):
                    continue
                method, path, version = streams.pop(stream).splitlines()[0].decode().split()
                assert method == 'GET' and version == 'HTTP/1.1'
                assert path in (PATH, PATH + '/file')
                requests.append(path)
                file = path != PATH
                size = dataset.stat().st_size if file else len(manifest)
                mime = 'application/octet-stream' if file else 'application/json'
                prefix = struct.pack('<BI', 2, stream)
                socket.send(prefix + (f'HTTP/1.1 200 OK\r\nContent-Type: {mime}\r\n'
                                      f'Connection: close\r\nContent-Length: {size}\r\n\r\n').encode())
                with dataset.open('rb') if file else BytesIO(manifest) as source:
                    while chunk := source.read(65536):
                        if file:
                            time.sleep(float(os.environ.get('PACE', '0.026')))
                        socket.send(prefix + chunk)
                socket.send(struct.pack('<BIB', 4, stream, 2))
    return handle


def boot(context, url, relay=None):
    page = context.new_page()
    page.goto(url)
    page.locator('#network').click()
    expect(page.locator('#wispEnabled')).not_to_be_checked()
    if relay:
        page.locator('#wispEnabled').check()
        page.locator('#wispUrl').fill(relay)
    page.locator('[data-panel=machine]').click()
    page.locator('#heap').focus()
    page.keyboard.press('Home')
    for _ in range(5):
        page.keyboard.press('ArrowRight')
    assert page.locator('#heap').input_value() == '5'
    page.locator('[data-panel=media]').click()
    page.locator('#zfsDisk').check()
    page.locator('#done').click()
    page.locator('input[type=file]').set_input_files(Path(os.environ['PI']).resolve(strict=True))
    expect(page.locator('#command')).to_be_focused(timeout=90000)
    return page


def run(page, line, timeout=120000):
    entry = page.locator('#command')
    sent = line + '; print result=$?'
    entry.fill(sent)
    entry.press('Enter')
    expect(entry).to_be_enabled(timeout=timeout)
    output = page.locator('#output').text_content().rsplit(sent + '\n', 1)[-1]
    data, marker, rest = output.rpartition('result=')
    assert marker and rest.splitlines()[0] == '0', output[-500:]
    print(line, data[-120:])
    return data.strip()


def test_import():
    manifest = Path(os.environ['BASE_MANIFEST']).read_bytes()
    dataset = Path(os.environ['BASE_ZFS'])
    info = json.loads(manifest)
    assert info['uuid'] == UUID and info['files'][0]['sha1'] == SHA1
    assert info['files'][0]['size'] == dataset.stat().st_size == 248683168
    with dataset.open('rb') as source:
        assert hashlib.file_digest(source, 'sha1').hexdigest() == SHA1

    handler = partial(SimpleHTTPRequestHandler, directory='build/site')
    with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server, sync_playwright() as pw:
        url = f'http://127.0.0.1:{server.server_port}'
        requests = []
        fixture = image_source(manifest, dataset, requests)
        with TemporaryDirectory() as profile, serve(fixture, '127.0.0.1', 0, origins=[url]) as endpoint:
            Thread(target=server.serve_forever, daemon=True).start()
            Thread(target=endpoint.serve_forever, daemon=True).start()
            try:
                with pw.chromium.launch_persistent_context(profile) as context:
                    page = boot(context, url, f'ws://127.0.0.1:{endpoint.socket.getsockname()[1]}/wisp/')
                    expect(page.locator('#diskStatus')).to_contain_text('· 0 bytes stored')
                    run(page, 'zpool create zones c0t0d0')
                    run(page, f'imgadm import -S http://images.example.test:8080 {UUID}', 2400000)
                with pw.chromium.launch_persistent_context(profile) as cold:
                    page = boot(cold, url)
                    assert UUID in run(page, 'imgadm list')
                    saved = json.loads(run(page, 'imgadm get ' + UUID))
                    assert saved['manifest']['files'][0]['sha1'] == SHA1
                    assert run(page, 'zfs get -Hp -o value guid ' + SNAPSHOT) == '12569885133236075998'
                    run(page, 'zfs clone ' + SNAPSHOT + ' zones/guest')
                    assert 'SmartOS x86_64' in run(page, 'cat /zones/guest/root/etc/release')
                assert requests == [PATH, PATH + '/file']
            finally:
                endpoint.shutdown()
                server.shutdown()


if __name__ == '__main__':
    test_import()
