"""After make site, set PI to a trusted local image. No relay or guest disk."""
import base64
import os
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread

from playwright.sync_api import expect, sync_playwright


def inventory(page):
    command = page.locator('#command')
    links = page.locator('#vmLinks')
    page.locator('input[type=file]').set_input_files(Path(os.environ['PI']).resolve(strict=True))
    expect(command).to_be_focused(timeout=30000)
    expect(links).to_be_hidden()
    page.locator('#config').click()
    page.get_by_label('Run init').check()
    page.locator('#reboot').click()
    expect(page.locator('#inspect')).to_be_visible(timeout=300000)
    expect(page.locator('#state')).to_have_text('Console login')
    expect(page.locator('#output')).to_contain_text('wscons login:')
    expect(page.locator('#message')).to_contain_text('pauses before sign-in')
    assert '\x1b[' not in page.locator('#output').text_content()
    page.locator('#inspect').click()
    expect(command).to_be_focused(timeout=30000)
    command.fill('vmadm list')
    page.locator('#browser').click()
    for path, token in [('ping', 'pong'), ('status', 'running'), ('vms', '[]'), ('ping', 'pong')]:
        links.locator(f'[data-path="{path}"]').click()
        expect(page.locator('#guestAddress')).to_have_value('http://127.0.0.1:9090/' + path)
        expect(page.locator('#guestGo')).to_be_enabled(timeout=18000)
        expect(page.frame_locator('#previewBody').locator('body')).to_contain_text(token)
    page.locator('[data-show="screen"]').click()
    expect(command).to_have_value('vmadm list')
    command.press('Enter')
    expect(page.locator('#output')).to_contain_text('ALIAS', timeout=20000)


def exercise(page):
    command = page.locator('#command')
    queue = page.locator('#queueGet')
    port = page.locator('#previewPort')
    status = page.locator('#previewStatus')
    frame = page.frame_locator('#previewBody')
    console = page.locator('[data-show="screen"]')
    page.locator('input[type=file]').set_input_files(Path(os.environ['PI']).resolve(strict=True))
    expect(command).to_be_focused(timeout=30000)

    page.locator('#network').click()
    port.fill('65536')
    queue.click()
    expect(queue).to_be_visible()
    port.fill('8123')
    queue.click()
    expect(command).to_be_focused()
    expect(page.locator('#queuedGet')).to_contain_text('8123')
    assert command.input_value().endswith('nc -4 -l 127.0.0.1 8123')
    command.press('Enter')
    expect(status).to_contain_text('127.0.0.1:8123 · HTTP/1.0 200 OK', timeout=20000)
    expect(frame.locator('h1')).to_have_text('Hello from SmartOS')
    expect(frame.locator('p')).to_contain_text('SunOS unkernel')
    assert page.locator('#previewBody').get_attribute('sandbox') == ''
    assert frame.locator('h1').evaluate('() => window.origin') == 'null'
    console.click()
    expect(page.locator('#output')).to_contain_text('GET / HTTP/1.0')
    expect(command).to_be_focused()

    def send(cmd):
        command.fill(cmd)
        page.locator('#network').click()
        queue.click()
        assert command.input_value() == cmd
        command.press('Enter')
        expect(status).to_be_visible(timeout=20000)

    command.fill('print preserved')
    page.locator('#network').click()
    report = page.locator('#systemReport')
    report.click()
    expect(page.locator('#previewHint')).to_contain_text('Clear the prompt')
    page.locator('#close').click()
    expect(command).to_have_value('print preserved')
    command.fill('')
    page.locator('#network').click()
    report.click()
    assert 'zoneadm list -cv' in command.input_value()
    assert command.input_value().endswith('nc -4 -l 127.0.0.1 8123)')
    command.press('Enter')
    output = frame.locator('pre')
    expect(output).to_contain_text('SunOS unkernel', timeout=30000)
    for text in ['global', 'running', 'File systems', 'boot_archive', 'Processes', 'ksh']:
        expect(output).to_contain_text(text)
    console.click()
    expect(command).to_be_focused()

    send('nc -4 -d -l 127.0.0.1 8124')
    expect(status).to_contain_text('No matching guest listener')
    console.click()
    send('uname -s')
    expect(status).to_contain_text('No matching guest listener')
    expect(page.locator('#previewBody')).to_be_hidden()
    console.click()
    # Only static formatting and text reach the sandbox. No subresource loads.
    send(r"""printf 'HTTP/1.0 200 OK\r\nContent-Type: text/html\r\n\r\n"""
         """<h2 id="a">Preview</h2><img src="/never-fetch"><a href="/">Here</a>' | nc -4 -l 127.0.0.1 8123""")
    expect(frame.locator('h2')).to_have_text('Preview')
    assert frame.locator('h2').get_attribute('id') is None
    expect(frame.locator('img, a')).to_have_count(0)
    expect(frame.locator('span')).to_have_text('Here')
    console.click()
    send(r"""printf 'HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\n<h1>Text</h1>' | nc -4 -l 127.0.0.1 8123""")
    expect(frame.locator('pre')).to_have_text('<h1>Text</h1>')
    expect(frame.locator('h1')).to_have_count(0)
    console.click()
    send(r"""printf 'HTTP/1.0 200 OK\r\nContent-Length: 12\r\n\r\nshort' | nc -4 -l 127.0.0.1 8123""")
    expect(status).to_contain_text('Incomplete HTTP response')
    console.click()
    send(r"""printf 'HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n"""
         r"""4\r\n{"n"\r\n3\r\n:1}\r\n0\r\n\r\n' | nc -4 -l 127.0.0.1 8123""")
    expect(frame.locator('pre')).to_have_text('{"n":1}')
    console.click()
    page.locator('#network').click()
    queue.click()
    page.locator('#cancelGet').click()
    expect(page.locator('#queuedGet')).to_be_hidden()
    command.fill('print done')
    command.press('Enter')
    expect(page.locator('#output')).to_contain_text('\ndone\n')
    expect(command).to_be_focused()
    page.locator('#network').click()
    page.locator('#getNow').click()
    expect(status).to_contain_text('No matching guest listener')
    console.click()
    png = base64.b64decode('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=')
    octets = ''.join(f'\\0{v:03o}' for v in png)
    command.fill(
        r"""(printf 'HTTP/1.0 200 OK\r\nContent-Type: text/html\r\n\r\n"""
        r"""<link rel="stylesheet" href="https://example.org/never-fetch"><link rel="stylesheet" href="/style.css">"""
        r"""<h2>Logo</h2><img src="/logo.png" alt="Pixel"><img src="https://example.org/never-fetch">"""
        r"""<img src="http://localhost:8124/no">' | nc -4 -l 127.0.0.1 8123; """
        r"""printf 'HTTP/1.0 200 OK\r\nContent-Type: image/png\r\n\r\n%b' """
        f"'{octets}' | nc -4 -l 127.0.0.1 8123; "
        r"""printf 'HTTP/1.0 200 OK\r\nContent-Type: text/css\r\n\r\n"""
        r"h2{color:#123456;background:url(https://example.org/never-fetch)}' | nc -4 -l 127.0.0.1 8123) &")
    command.press('Enter')
    expect(command).to_be_enabled(timeout=20000)
    page.locator('#network').click()
    page.locator('#getNow').click()
    expect(frame.locator('h2')).to_have_text('Logo', timeout=10000)
    expect(frame.locator('img')).to_have_count(0)
    expect(page.locator('#pageLinks button')).to_have_count(2)
    page.get_by_role('button', name='Load image · Pixel').click()
    pixel = frame.locator('img')
    expect(pixel).to_have_attribute('alt', 'Pixel', timeout=10000)
    page.get_by_role('button', name='Load styles').click()
    expect(frame.locator('h2')).to_have_css('color', 'rgb(18, 52, 86)', timeout=10000)
    expect(frame.locator('h2')).to_have_css('background-image', 'none')
    assert frame.locator('h2').evaluate('() => window.origin') == 'null'
    assert pixel.evaluate('async el => {await el.decode(); return el.naturalWidth}') == 1
    expect(page.locator('#guestAddress')).to_have_value('http://127.0.0.1:8123/')
    expect(frame.locator('h2')).to_have_text('Logo')
    console.click()
    expect(page.locator('#output')).to_contain_text('GET /logo.png HTTP/1.0')
    expect(page.locator('#output')).to_contain_text('GET /style.css HTTP/1.0')
    command.fill('print preserved')
    page.locator('#network').click()
    page.locator('#backgroundExample').click()
    expect(page.locator('#previewHint')).to_contain_text('clear its prompt')
    page.locator('#close').click()
    expect(command).to_have_value('print preserved')
    command.fill('')
    page.locator('#network').click()
    page.locator('#backgroundExample').click()
    expect(command).to_be_focused()
    assert 'nc -4 -l 127.0.0.1 8123' in command.input_value()
    command.press('Enter')
    expect(command).to_be_enabled(timeout=20000)
    # Allow multiple empty accept retries before the first request.
    page.wait_for_timeout(350)
    command.fill('print untouched')
    page.locator('#network').click()
    page.locator('#getNow').click()
    expect(status).to_contain_text('HTTP/1.0 200 OK', timeout=7000)
    expect(frame.locator('h1')).to_have_text('Visit 1', timeout=10000)
    for visit in (2, 3):
        page.locator('#refreshGet').click()
        expect(frame.locator('h1')).to_have_text(f'Visit {visit}', timeout=10000)
        assert frame.locator('h1').evaluate('() => window.origin') == 'null'
    page.locator('#pageLinks button').click()
    expect(frame.locator('h1')).to_have_text('Visit 4', timeout=10000)
    address = page.locator('#guestAddress')
    expect(address).to_have_value('http://127.0.0.1:8123/status')
    address.fill('http://example.org/never-fetch')
    address.press('Enter')
    expect(status).to_contain_text('127.0.0.1 or localhost')
    address.fill('/zones?limit=3')
    address.press('Enter')
    expect(frame.locator('h1')).to_have_text('Visit 5', timeout=10000)
    page.locator('#guestBack').click()
    expect(frame.locator('h1')).to_have_text('Visit 6', timeout=10000)
    expect(address).to_have_value('http://127.0.0.1:8123/status')
    page.locator('#guestForward').click()
    expect(frame.locator('h1')).to_have_text('Visit 7', timeout=10000)
    expect(address).to_have_value('http://127.0.0.1:8123/zones?limit=3')
    # POST is a separate, explicit action. A rejected request must not
    # advance the guest counter. Refresh and Back are always GET.
    api = page.locator('#guestApi')
    api.locator('summary').click()
    body = page.locator('#guestJson')
    send_json = page.locator('#sendJson')
    address.fill('/change?dry=1')
    for invalid in ('{', '"' + 'é' * 4096 + '"'):
        body.fill(invalid)
        send_json.click()
        expect(status).to_contain_text('valid JSON')
    data = '{"name":"café"}'
    body.fill(data)
    for invalid in ('http://example.org/never-fetch', 'http://u:p@localhost:8123/no'):
        address.fill(invalid)
        send_json.click()
        expect(status).to_contain_text('127.0.0.1 or localhost')
    address.fill('/change?dry=1')
    send_json.click()
    expect(frame.locator('h1')).to_have_text('Visit 8', timeout=10000)
    expect(body).to_have_value('')
    expect(body).to_be_hidden()
    api.locator('summary').click()
    body.fill('{"draft":true}')
    page.locator('#refreshGet').click()
    expect(body).to_have_value('')
    expect(frame.locator('h1')).to_have_text('Visit 9', timeout=10000)
    page.locator('#guestBack').click()
    expect(frame.locator('h1')).to_have_text('Visit 10', timeout=10000)
    console.click()
    output = page.locator('#output')
    expect(output).to_contain_text('POST /change?dry=1 HTTP/1.0')
    expect(output).to_contain_text('Content-Type: application/json')
    expect(output).to_contain_text(f'Content-Length: {len(data.encode())}')
    expect(output).to_contain_text(data)
    expect(output).to_contain_text('GET /change?dry=1 HTTP/1.0')
    assert output.text_content().count('POST /change?dry=1 HTTP/1.0') == 1
    assert '{"draft":true}' not in output.text_content()
    expect(page.locator('#output')).to_contain_text('GET /zones?limit=3 HTTP/1.0')
    expect(command).to_have_value('print untouched')
    page.locator('#browser').click()
    expect(address).to_have_value('http://127.0.0.1:8123/zones?limit=3')
    console.click()
    expect(command).to_have_value('print untouched')
    command.press('Enter')
    expect(page.locator('#output')).to_contain_text('\nuntouched\n')
    expect(command).to_be_focused()
    page.locator('#restart').click()
    expect(command).to_be_focused(timeout=30000)
    expect(page.locator('#previewTab')).to_be_hidden()
    assert page.locator('#previewBody').get_attribute('srcdoc') is None


handler = partial(SimpleHTTPRequestHandler, directory='build/site')
with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server, sync_playwright() as pw:
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        browser = pw[os.environ.get('BROWSER', 'chromium')].launch()
        page = browser.new_page(viewport={'width': 375, 'height': 740})
        requests = []
        errors = []
        page.on('request', lambda req: requests.append(req.url))
        page.on('pageerror', lambda err: errors.append(str(err)))
        url = os.environ.get('SITE', f'http://127.0.0.1:{server.server_port}/')
        page.goto(url)
        if os.environ.get('VM_INVENTORY'):
            inventory(page)
        else:
            exercise(page)
        assert not errors, errors
        assert all(r.startswith((url, 'blob:')) and 'never-fetch' not in r for r in requests), requests
        print(browser.version, 'verified guest HTTP preview on loopback with no guest network')
        browser.close()
    finally:
        server.shutdown()
