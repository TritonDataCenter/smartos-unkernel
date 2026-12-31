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
        page.goto(f"http://127.0.0.1:{server.server_port}")
        page.locator("input").set_input_files(archive)
        status = page.get_by_role("status")
        expect(status).to_contain_text("System call 209 (resolvepath)", timeout=15000)
        expect(status).to_contain_text("illumos systeminfo(5) returned 6")
        expect(status).to_contain_text("Requested path · /lib/ld.so.1")
        print(browser.version, status.inner_text(), sep="\n")
        browser.close()
    finally:
        server.shutdown()
