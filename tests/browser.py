"""Optional local browser integration test. Run after make site."""
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
from threading import Thread

from playwright.sync_api import expect, sync_playwright

archive = Path(os.environ["PI"]).resolve(strict=True)
handler = partial(SimpleHTTPRequestHandler, directory="build/site")
with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server, sync_playwright() as playwright:
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        browser = playwright.chromium.launch()
        page = browser.new_page()
        requests = []
        page.on("request", lambda request: requests.append(request))
        page.goto(f"http://127.0.0.1:{server.server_port}")
        boot = page.locator("#boot")
        status = page.locator("#trace")
        expect(boot).to_contain_text("illumos main → startup")
        expect(boot).to_contain_text("kmem · 66 caches")
        expect(boot).to_contain_text("110 priority levels · 0 queued")
        expect(boot).to_contain_text("6 context switches · 0 queued")
        expect(boot).to_contain_text("cv_signal · kthread 1 woke")
        expect(boot).to_contain_text("Timer · kthread 1 woke")
        expect(status).to_contain_text("Waiting for a UFS boot archive")
        restart = page.get_by_role("button", name="Restart")
        restart.click()
        expect(boot).to_contain_text("110 priority levels")
        image = page.locator("input[type=file]")
        image.set_input_files({"name": "short", "mimeType": "application/octet-stream",
                               "buffer": b"short"})
        expect(boot).to_contain_text("Short read from boot archive")
        expect(status).to_contain_text("Linker test skipped")
        image.set_input_files(archive)
        expect(status).to_contain_text("Completed door calls · ", timeout=90000)
        expect(status).to_contain_text("resolvepath(/sbin/init) returned 10", timeout=240000)
        expect(boot).to_contain_text("boot_ufs · /sbin/init · 63048 bytes")
        expect(boot).to_contain_text("boot_ufs · /lib/ld.so.1 · 299500 bytes")
        switches = [line for line in boot.inner_text().splitlines()
                    if line.startswith(("swtch", "boot_ufs"))]
        assert switches == ["swtch · kthread 0 → 1", "swtch · kthread 1 → 0",
                            "swtch · kthread 0 → 1", "swtch · kthread 1 → 0",
                            "swtch · kthread 0 → 1", "boot_ufs · /sbin/init · 63048 bytes",
                            "boot_ufs · /lib/ld.so.1 · 299500 bytes", "swtch · kthread 1 → 0"]
        expect(status).to_contain_text("illumos systeminfo(5) returned 6")
        expect(status).to_contain_text("resolvepath(/lib/ld.so.1) returned 12")
        expect(status).to_contain_text("mmapobj · /lib/libc.so.1")
        expect(status).to_contain_text("open(/etc/svc/volatile/init.state) returned 3")
        expect(status).to_contain_text("open(/system/contract/process/template) returned 3")
        expect(status).to_contain_text("PID 6 exec /lib/svc/bin/svc.configd")
        expect(status).to_contain_text("open(/etc/inittab)")
        expect(status).to_contain_text("PID 2 exec /sbin/autopush")
        expect(status).to_contain_text("PID 3 exec /sbin/soconfig")
        expect(status).to_contain_text("PID 4 exec /lib/svc/bin/svc.startd")
        expect(status).to_contain_text("open(/dev/null) returned 0")
        expect(status).to_contain_text("open(/etc/svc/repository.db) returned 0")
        expect(status).to_contain_text("open(/etc/svc/volatile/svc_nonpersist.db) returned")
        expect(status).to_contain_text("PID 7 attached door /etc/svc/volatile/repository_door")
        expect(status).to_contain_text("open(/etc/svc/volatile/startd.ready) returned")
        expect(status).to_contain_text("Deferred door calls · 1")
        expect(status).to_contain_text("PID 7 registered as a door server")
        expect(status).to_contain_text("Completed door calls · ")
        expect(status).to_contain_text("PID 6 exited with status 0")
        expect(status).to_contain_text("open(/system/contract/process/4/ctl) returned 4")
        expect(restart).to_be_enabled()
        restart.click()
        expect(status).to_contain_text("PID 6 exec /lib/svc/bin/svc.configd", timeout=60000)
        expect(boot).to_contain_text("boot_ufs · /sbin/init · 63048 bytes")
        page.set_viewport_size({"width": 375, "height": 780})
        assert page.evaluate("document.documentElement.scrollWidth <= innerWidth")
        shell = page.get_by_role("button", name="Start shell")
        command = page.get_by_role("textbox", name="Shell command")
        output = page.locator("#output")
        shell.click()
        expect(command).to_be_focused(timeout=30000)
        expect(output).to_have_text("smartos#")
        for line in ["x=21", "uname -a", "ls /etc/sock2path.d", "cat /etc/release",
                     "print $((x*2))", "print $KSH_VERSION"]:
            command.fill(line)
            command.press("Enter")
            expect(output).to_contain_text(line)
        expect(output).to_contain_text("SunOS unkernel 5.11 wasm64")
        expect(output).to_contain_text("driver%2Fnetwork%2Fbpf")
        expect(output).to_contain_text("SmartOS 20260831T080059Z")
        expect(output).to_contain_text("42")
        expect(output).to_contain_text("Version jM 93u+")
        assert page.evaluate("document.documentElement.scrollWidth <= innerWidth")
        command.fill("exit 7")
        command.press("Enter")
        expect(status).to_contain_text("Exited with status 7")
        expect(command).to_be_hidden()
        shell.click()
        expect(command).to_be_focused()
        restart.click()
        expect(command).to_be_hidden()
        expect(status).to_contain_text("PID 6 exec /lib/svc/bin/svc.configd", timeout=60000)
        assert all(r.method == "GET" and r.url.startswith(page.url) for r in requests)
        print(browser.version, boot.inner_text(), status.inner_text(), sep="\n")
        browser.close()
    finally:
        server.shutdown()
