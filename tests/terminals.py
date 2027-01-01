"""Exercise concurrent Korn shells in a single local browser worker."""
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
from threading import Thread

from playwright.sync_api import expect, sync_playwright

archive = Path(os.environ["PI"]).resolve(strict=True)
handler = partial(SimpleHTTPRequestHandler, directory="build/site")
with ThreadingHTTPServer(("127.0.0.1", 0), handler) as server, sync_playwright() as playwright:
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        browser = playwright[os.getenv("BROWSER", "chromium")].launch()
        page = browser.new_page()
        errors = []
        page.on("pageerror", lambda error: errors.append(str(error)))
        page.goto(os.environ.get("SITE", f"http://127.0.0.1:{server.server_port}"))
        command, output = page.locator("#command"), page.locator("#output")
        monitor = page.locator("#monitorButton")
        rows = page.locator("#processRows")
        expect(monitor).to_be_hidden()
        page.locator('input[type=file]').set_input_files(archive)
        expect(command).to_be_visible(timeout=30000)

        def run(line):
            command.fill(line)
            command.press("Enter")
            expect(command).to_be_enabled(timeout=15000)
            return output.text_content()

        run("x=alpha; print shared > /tmp/from-console")
        command.fill("prstat -Z")
        command.press("Enter")
        expect(output).to_contain_text("ZONEID", timeout=10000)
        page.locator("#newTab").click()
        expect(command).to_be_enabled(timeout=10000)
        listing = run("ps -ef; tty; cat /tmp/from-console; x=beta")
        assert "prstat -Z" in listing and "pts/1" in listing, listing
        assert "ZONEID" not in listing and "\nshared\n" in listing
        command.fill("draft")
        monitor.click()
        expect(rows).to_contain_text("prstat")
        expect(rows).not_to_contain_text("-Z")
        expect(page.locator("#monitorStats")).to_contain_text("128 MiB kernel heap")
        entry = rows.locator("tr").filter(has_text="prstat").locator("td").all_text_contents()
        assert re.search(r"\b" + entry[0] + r"\s+" + entry[2] + r"\s+.*prstat -Z", listing), listing
        assert entry[3] == "0" and int(entry[4]) > 0
        tick = page.locator("#monitorTime")
        expect(tick).not_to_have_text(tick.text_content())
        page.locator("#toConsole").click()
        expect(command).to_have_value("draft")
        run("cd /etc")
        command.fill("cat rel")
        command.press("Tab")
        expect(command).to_have_value("cat release ")
        page.locator('[data-pty="0"]').click()
        expect(page.locator("#interrupt")).to_be_visible()
        page.keyboard.press("Control+c")
        expect(command).to_be_enabled(timeout=10000)
        assert "\nalpha 130\n" in run('print "$x $?"')
        page.locator('[data-pty="1"]').click()
        expect(command).to_have_value("cat release ")
        assert "\nbeta\n" in run('print "$x"')
        command.press("ArrowUp")
        expect(command).to_have_value('print "$x"')
        command.fill("/usr/bin/sleep 30")
        command.press("Enter")
        expect(page.locator("#interrupt")).to_be_visible(timeout=10000)
        page.keyboard.press("Control+z")
        expect(command).to_be_enabled(timeout=10000)
        assert re.search(r"jobs -l\n.*Stopped", run("jobs -l"))
        command.fill("fg %1")
        command.press("Enter")
        expect(page.locator("#interrupt")).to_be_visible(timeout=10000)
        page.keyboard.press("Control+c")
        expect(command).to_be_enabled(timeout=10000)
        assert "\nstatus=130\n" in run("print status=$?")
        before = re.findall(r"columns = (\d+)", run("stty -a"))[-1]
        page.set_viewport_size({"width": 375, "height": 740})
        expect(page.locator("#newTab")).to_be_in_viewport()
        expect(monitor).to_be_in_viewport()
        monitor.click()
        expect(rows).not_to_contain_text("prstat")
        expect(rows.locator("tr")).to_have_count(2)
        page.locator("#toConsole").click()
        after = re.findall(r"columns = (\d+)", run("stty -a"))[-1]
        assert int(before) > int(after) > 0
        command.fill("prstat -Z")
        command.press("Enter")
        expect(output).to_contain_text("ZONEID", timeout=10000)
        page.keyboard.press("Control+z")
        expect(command).to_be_enabled(timeout=10000)
        assert re.search(r"jobs -l\n.*Stopped", run("jobs -l"))
        command.fill("fg %1")
        command.press("Enter")
        expect(page.locator("#interrupt")).to_be_visible(timeout=10000)
        expect(output).to_contain_text(re.compile("ZONEID.*ZONEID", re.S), timeout=12000)
        page.get_by_role("button", name="Close shell 2").click()
        expect(page.locator('[data-pty="1"]')).to_have_count(0)
        assert "pts/1" not in run("who; ps -ef")
        page.locator("#newTab").click()
        expect(command).to_be_enabled(timeout=10000)
        assert output.text_content() == "smartos# "
        command.fill("exit")
        command.press("Enter")
        expect(page.locator('[data-pty="1"]')).to_have_count(0)
        monitor.click()
        expect(rows.locator("tr")).to_have_count(1)
        page.locator("#restart").click()
        expect(rows.locator("tr")).to_have_count(0)
        expect(command).to_be_focused(timeout=30000)
        assert not errors, errors
        browser.close()
    finally:
        server.shutdown()
