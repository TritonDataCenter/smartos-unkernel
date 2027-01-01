"""Exercise sparse disk recovery in a disposable browser profile after make site."""
import os
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread

from playwright.sync_api import sync_playwright, expect

handler = partial(SimpleHTTPRequestHandler, directory='build/site')
with TemporaryDirectory() as path, ThreadingHTTPServer(('127.0.0.1', 0), handler) as server, sync_playwright() as pw:
    Thread(target=server.serve_forever, daemon=True).start()
    engine = os.environ.get('BROWSER', 'chromium')
    context = pw[engine].launch_persistent_context(path)
    page = context.new_page()
    errors = []
    page.on('pageerror', lambda e: errors.append(str(e)))
    page.goto(os.environ.get('SITE', f'http://127.0.0.1:{server.server_port}/'))
    loc = page.locator
    cmd = loc('#command')
    info = loc('#backupStatus')

    def run(line):
        offset = len(loc('#output').text_content())
        cmd.fill(line)
        cmd.press('Enter')
        expect(cmd).to_be_enabled(timeout=30000)
        return loc('#output').text_content()[offset:]

    def reboot():
        loc('#reboot').click()
        expect(cmd).to_be_focused(timeout=30000)

    def restore(file):
        with page.expect_file_chooser() as picker:
            loc('#importDisk').click()
        picker.value.set_files(file)

    loc('#storage').click()
    expect(loc('#capacity')).to_be_visible()
    loc('#dataDisk').check()
    loc('#done').click()
    loc('input[type=file]').set_input_files(Path(os.environ['PI']).resolve())
    expect(cmd).to_be_focused(timeout=30000)
    write = 'print -n {} | dd of=/dev/dsk/c0t0d0 bs=512 seek=6291456 conv=notrunc'
    read = 'dd if=/dev/rdsk/c0t0d0 bs=1 iseek=3221225472 count=7'
    run(write.format('SmartOS'))
    assert 'SmartOS' in run(read)
    loc('#storage').click()
    loc('#exportDisk').click()
    expect(info).to_contain_text('in use')
    loc('#dataDisk').uncheck()
    reboot()
    loc('#storage').click()
    loc('#dataDisk').check()
    with page.expect_download() as download:
        loc('#exportDisk').click()
    backup = Path(path) / 'copy.smdisk'
    download.value.save_as(backup)
    data = bytearray(backup.read_bytes())
    assert len(data) == 32 + 8 + 4096 + 64
    data[40] ^= 1
    bad = Path(path) / 'bad.smdisk'
    bad.write_bytes(data)
    restore(bad)
    expect(info).to_contain_text('checksum mismatch')
    expect(loc('#diskCopy')).to_be_hidden()
    # Leave a real incomplete OPFS header as if the tab closed during import.
    # This separate worker exits after beginFormat and never marks it complete.
    page.evaluate("""async () => {
        const worker = new Worker(URL.createObjectURL(new Blob([`
            import {OpfsDisk} from "${new URL('./unkernel/core/opfs-disk.mjs', location.href)}";
            import {opfsDiskDir} from "${new URL('./unkernel/web/opfs.mjs', location.href)}";
            import {diskSize, diskIdentity} from "${new URL('./boot/storage.mjs', location.href)}";
            const name = 'smartos-copy-raw-' + crypto.randomUUID();
            const disk = await OpfsDisk.open(await opfsDiskDir(name), {name});
            await disk.beginFormat({identity:diskIdentity(name), size:diskSize});
            await disk.putBlocks([[1,new Uint8Array(4096).fill(42)]]);
            postMessage('interrupted');
        `], {type:'text/javascript'})), {type:'module'});
        await new Promise((resolve,reject) => {
            worker.onmessage = resolve;
            worker.onerror = () => reject(Error('test worker failed'));
        });
        worker.terminate();
    }""")
    restore(backup)
    expect(info).to_contain_text('separate copy')
    expect(loc('#dataDisk')).not_to_be_checked()
    recovery = loc('#diskCopy').input_value()
    assert recovery.startswith('smartos-copy-raw-')
    reboot()
    assert 'SmartOS' in run(read)
    run(write.format('changed'))
    assert 'changed' in run(read)
    loc('#storage').click()
    loc('#dataDisk').check()
    reboot()
    assert 'SmartOS' in run(read)
    page.reload()
    loc('#storage').click()
    expect(loc('#diskCopy')).to_be_visible()
    expect(loc('#diskCopy option')).to_have_count(2)
    assert loc('#diskCopy').input_value() == ''
    loc('#diskCopy').select_option(recovery)
    loc('#done').click()
    loc('input[type=file]').set_input_files(Path(os.environ['PI']).resolve())
    expect(cmd).to_be_focused(timeout=30000)
    assert 'changed' in run(read)
    assert not errors, errors
    print(engine, 'verified disk backup and independent recovery above 2 GiB')
    context.close()
    server.shutdown()
