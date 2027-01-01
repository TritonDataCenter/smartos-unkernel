"""Opt-in network test for the pinned public image. Run after make site."""
import json
import os
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from threading import Thread
from tempfile import TemporaryDirectory
from playwright.sync_api import expect, sync_playwright

handler = partial(SimpleHTTPRequestHandler, directory="build/site")
with TemporaryDirectory() as profile, ThreadingHTTPServer(("127.0.0.1", 0), handler) as server, sync_playwright() as playwright:
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        engine = os.environ.get('BROWSER', 'chromium')
        context = playwright[engine].launch_persistent_context(profile, viewport={"width": 375, "height": 740})
        version = context.browser.version
        page = context.new_page()
        page.add_init_script("""new MutationObserver((_, observer) => {
            const input = document.querySelector('#command');
            if (input && !input.form.hidden && !input.disabled && !input.closest('[hidden]')) {
                window.promptMs = Math.round(performance.now());
                observer.disconnect();
            }
        }).observe(document, {attributes:true, subtree:true});""")
        requests = []
        page.on("request", lambda request: requests.append(request))
        no_storage = os.environ.get("NO_STORAGE") == "1"
        if no_storage:
            page.add_init_script("Object.defineProperty(navigator, 'storage', {value: undefined})")
        page.goto(os.environ.get('SITE', f"http://127.0.0.1:{server.server_port}/"))
        expect(page.locator('#quick, #quickInfo')).to_have_count(0)
        expect(page.locator('#demo')).to_have_text('Download and start shell')
        demo = page.locator("#demo")
        expect(demo).to_be_in_viewport()
        expect(page.locator("#pick")).to_be_in_viewport()
        news = page.locator("#whatsNew")
        expect(news).to_be_in_viewport()
        news.click()
        notes = page.locator("#changes")
        expect(notes).to_be_visible()
        expect(notes).to_contain_text("Start saved image")
        expect(notes).to_contain_text("zvolctl snapshot first")
        expect(notes).to_contain_text("zvolctl create")
        expect(notes).to_contain_text("imgadm sources")
        expect(notes).to_contain_text("zpool upgrade -v")
        expect(notes).to_contain_text("sysinfo -f")
        expect(notes).to_contain_text("December 31, 2026")
        page.locator("#close").click()
        expect(demo).to_be_in_viewport()
        assert all(r.url.startswith(page.url) for r in requests)
        expect(page.locator('#official')).not_to_be_checked()
        demo.click()
        expect(page.locator('#official')).to_be_disabled()
        expect(page.locator("#cancel")).to_be_visible()
        page.reload()
        expect(page.locator("#download")).to_contain_text("Startup was interrupted")
        demo.click()
        page.locator("#cancel").click()
        expect(demo).to_be_enabled()
        expect(page.locator('#official')).to_be_enabled()
        page.reload()
        expect(page.locator("#download")).to_be_empty()
        demo.click()
        page.wait_for_function("""() => !document.querySelector('#command').form.hidden ||
            (!document.querySelector('#choose').hidden && !document.querySelector('#demo').disabled)""", timeout=240000)
        assert not any('.pack' in r.url for r in requests)
        assert page.locator('#command').is_visible(), page.locator('#download').inner_text()
        expect(page.locator('#steps')).to_contain_text('Korn shell · amd64')
        assert page.evaluate("sessionStorage.getItem('try-smartos.starting')") is None
        output = page.locator('#output')
        command = page.locator('#command')
        page.locator("#config").click()
        page.locator('[data-panel="changes"]').click()
        expect(notes).to_be_visible()
        expect(page.locator("#machine")).to_be_hidden()
        page.keyboard.press("Escape")
        expect(command).to_be_visible()
        # Include the entire terminal response, so a warning on stderr
        # before the JSON also fails the test on a cold cache.
        before = output.text_content()
        command.fill("sysinfo")
        command.press("Enter")
        expect(command).to_be_enabled(timeout=30000)
        response = output.text_content()[len(before):]
        assert response.startswith("sysinfo\n") and response.endswith("smartos# "), response
        report = json.loads(response[len("sysinfo\n"):-len("smartos# ")])
        assert report["Live Image"] == "20261227T152814Z"
        assert report["CPU Type"] == "amd64"
        assert report["VM Capable"] is False and report["Bhyve Capable"] is False
        assert report["MiB of Memory"] == "128" and report["Disks"] == {}
        command.fill('ifcon')
        command.press('Tab')
        expect(command).to_have_value('ifconfig ')
        expect(command).to_be_focused()
        command.press('Enter')
        expect(output).to_contain_text('inet6 ::1/128')
        command.fill('cat /etc/rel')
        command.press('Tab')
        expect(command).to_have_value('cat /etc/release ')
        for line, check in [('ipcs -a', 'Semaphores:'), ('print status=$?', 'status=0'),
                            ('ipcrm -q 0', 'command stopped (125)'), ('print status=$?', 'status=125'),
                            ('ping 127.0.0.1', '127.0.0.1 is alive'), ('ping ::1', '::1 is alive'),
                            ('ping 4.2.2.1', 'Network is unreachable'), ('isainfo -b', '\n64\n'), ('ps -ef', '/usr/bin/amd64/ksh93 -i -p'), ('w', 'load average:'),
                            ('prstat -c -Z 1 1', 'ZONEID'), ('zfs list', 'no datasets available'),
                            ('file /sbin/ifconfig', 'ELF 32-bit'), ('df -k / /usr', 'lofi@1:disk'), ('find /etc -name release', '/etc/release'),
                            ('ls -l', 'bin -> usr/bin'), ('uname -a', 'SunOS unkernel'),
                            ('grep SmartOS /etc/release', '20261227T152814Z'),
                            ('imgadm --version', 'imgadm 3.9.5'),
                            ('imgadm sources', 'https://images.smartos.org'),
                            ('imgadm list; echo list-status=$?', 'list-status=0'),
                            ('print $((6*7))', '42'), ('cd /etc', None), ('pwd', '\n/etc\n'),
                            ('ls sock2path.d', 'driver%2Fnetwork%2Fbpf')]:
            page.locator('#command').fill(line)
            page.locator('#command').press('Enter')
            expect(page.locator('#command')).to_be_enabled()
            if check:
                expect(output).to_contain_text(check)
        previous_samples = output.inner_text().count('Total:')
        command.fill('prstat -Z')
        command.press('Enter')
        stop = page.locator('#interrupt')
        expect(stop).to_be_visible()
        page.wait_for_function("""n => document.querySelector('#output').textContent.split('Total:').length > n + 1""",
                               arg=previous_samples, timeout=10000)
        page.keyboard.press('Control+c')
        expect(command).to_be_enabled()
        command.fill('print interrupted=$?')
        command.press('Enter')
        expect(output).to_contain_text('interrupted=130')
        # Offline shell with no imported pool. Check that the command
        # fails cleanly and returns control without a stopped guest.
        command.fill("imgadm import 2f1dc911-6401-4fa4-8e9d-67ea2e39c271; echo import-status=$?")
        command.press("Enter")
        expect(output).to_contain_text("import-status=1", timeout=30000)
        # WebKit reports FileReaderSync reads from the local archive as blob URLs.
        local = (page.url, 'blob:' + page.url)
        external = [r for r in requests if not r.url.startswith(local)]
        assert external and all(r.method == 'GET' and r.url ==
            'https://us-central.manta.mnx.io/nick.wilkens@mnxsolutions.com/public/try-smartos/experimental/smartos-browser-only-rust-tools-20270101-r2-9f018bb948fc.tgz' for r in external)
        if no_storage:
            page.locator('#storage').click()
            expect(page.locator('#cacheStatus')).to_contain_text('this session only')
            expect(page.locator('#savedBoot')).to_be_hidden()
            print(version, 'verified session-only boot with storage blocked')
            context.close()
            raise SystemExit(0)
        # No repeat transfer, including when automatic startup is enabled.
        requests.clear()
        page.reload()
        expect(demo).to_have_text("Start saved image")
        page.locator('#official').check()
        expect(demo).to_have_text("Download and start shell")
        page.locator('#official').uncheck()
        demo.click()
        expect(command).to_be_focused(timeout=30000)
        page.locator('#storage').click()
        page.locator('#autoBoot').check()
        page.locator('#done').click()
        page.evaluate("sessionStorage.setItem('try-smartos.starting','1')")
        page.reload()
        expect(page.locator('#download')).to_contain_text('Startup was interrupted')
        expect(demo).to_have_text("Start saved image")
        expect(demo).to_be_enabled()
        page.reload()
        expect(command).to_be_focused(timeout=30000)
        print(version, 'automatic startup (ms)', page.evaluate('window.promptMs'))
        assert all(r.url.startswith(local) for r in requests)
        page.locator('#storage').click()
        page.locator('#removeBoot').click()
        expect(page.locator('#cacheStatus')).to_contain_text('Saved image removed')
        page.locator('#done').click()
        command.fill('print still-running')
        command.press('Enter')
        expect(output).to_contain_text('\nstill-running\n')
        page.reload()
        expect(demo).to_have_text("Download and start shell")
        print(version, 'verified cold and saved startup, cancellation and shell commands')
        context.close()
    finally:
        server.shutdown()
