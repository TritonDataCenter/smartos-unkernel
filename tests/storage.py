"""After make site, run with PI pointing to a trusted unpacked boot archive.
All writes go to a disposable Playwright browser context."""
import os
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from threading import Thread
from tempfile import TemporaryDirectory

from playwright.sync_api import expect, sync_playwright
from isolated_server import IsolatedHandler

archive = Path(os.environ['PI']).resolve(strict=True)
pair = os.environ.get('CPUS') == '2'
isolated = pair and os.environ.get('ISOLATE', '1') == '1'
handler = partial(IsolatedHandler if isolated else SimpleHTTPRequestHandler, directory='build/site')


def boot(context, url, attach=True, zfs=False):
    page = context.new_page()
    page.on('pageerror', lambda error: print('Page error', error))
    page.goto(url)
    if attach:
        page.locator('#storage').click()
        page.locator('#dataDisk').check()
        if zfs:
            page.locator('#zfsDisk').check()
            expect(page.locator('#dataDisk')).not_to_be_checked()
        page.locator('#done').click()
    page.locator('input[type=file]').set_input_files(archive)
    expect(page.locator('#command')).to_be_visible(timeout=30000)
    if pair:
        active = isolated and os.environ.get('BROWSER', 'chromium') == 'chromium'
        expect(page.locator('#steps')).to_contain_text('2 x86 workers' if active else '1 x86 worker')
    print(page.locator('#diskStatus').text_content())
    return page


def command(page, line):
    entry = page.locator('#command')
    previous = page.locator('#output').text_content()
    entry.fill(line)
    entry.press('Enter')
    expect(entry).to_be_enabled(timeout=30000)
    result = page.locator('#output').text_content()[len(previous):]
    print(result)
    return result


with TemporaryDirectory() as profile, ThreadingHTTPServer(('127.0.0.1', 0), handler) as server, sync_playwright() as playwright:
    Thread(target=server.serve_forever, daemon=True).start()
    try:
        engine = os.environ.get('BROWSER', 'chromium')
        context = playwright[engine].launch_persistent_context(profile)
        url = os.environ.get('SITE', f'http://127.0.0.1:{server.server_port}/')
        if pair:
            url += '?cpus=2'
        disk = '/dev/dsk/c0t0d0'
        raw = '/dev/rdsk/c0t0d0'
        first = boot(context, url)
        expect(first.locator('#diskStatus')).to_contain_text('Attached')
        expect(first.locator('#steps')).to_contain_text('Raw disk attached at /dev/dsk/c0t0d0')
        devices = command(first, f'ls -l {disk} {raw}')
        assert 'brw-------' in devices and 'crw-------' in devices
        assert 'c0t0d0' in command(first, 'ls /dev/dsk')
        assert 'no pools available' in command(first, 'zpool status')
        scan = command(first, 'zpool import -d /dev/dsk zones')
        assert 'no such pool available' in scan
        layout = command(first, 'zpool create -n zones c0t0d0')
        assert "would create 'zones'" in layout and '\n\t  c0t0d0' in layout
        command(first, f'print -n SmartOS | dd of={disk} bs=512 seek=6291456 conv=notrunc')
        read = f'dd if={raw} bs=1 iseek=3221225472 count=7'
        assert 'SmartOS' in command(first, read)
        assert 'raw=1' in command(first, 'zpool create -f zones c0t0d0; print raw=$?')
        first.locator('#restart').click()
        expect(first.locator('#command')).to_be_visible(timeout=30000)
        expect(first.locator('#diskStatus')).to_contain_text('Attached')
        assert 'SmartOS' in command(first, read)
        second = boot(context, url)
        expect(second.locator('#diskError')).to_contain_text('another tab')
        assert 'No such file' in command(second, f'ls {disk}')
        second.close()
        context.close()
        context = playwright[engine].launch_persistent_context(profile)
        reopened = boot(context, url)
        expect(reopened.locator('#diskStatus')).to_contain_text('Attached')
        assert 'no pools available' in command(reopened, 'zpool status')
        assert 'raw=1' in command(reopened, 'zpool create -f zones c0t0d0; print raw=$?')
        assert 'SmartOS' in command(reopened, read)
        usage = reopened.locator('#diskStatus').text_content()
        assert 'Attached' in usage
        print(engine, 'verified persisted data and exclusive access')
        if os.environ.get('POOL_CREATE') or os.environ.get('ZVOL'):
            # A different profile keeps this empty disk separate from zvolctl.
            with TemporaryDirectory() as empty:
                pool = playwright[engine].launch_persistent_context(empty)
                page = boot(pool, url, zfs=True)
                for args in ('-m none other', '-m /wrong zones', '-O compression=on zones'):
                    assert 'bad=1' in command(page, f'zpool create {args} c0t0d0; print bad=$?')
                assert 'no pools available' in command(page, 'zpool status')
                assert 'created=0' in command(page, 'zpool create -m none zones c0t0d0; print created=$?')
                assert 'pool already exists' in command(page, 'zpool create -f zones c0t0d0')
                names = 'zfs list -H -o name,type,mountpoint'
                assert command(page, names).splitlines()[1:-1] == ['zones\tfilesystem\tnone']
                assert command(page, 'zfs get -H -o value version zones').splitlines()[1] == '2'
                assert 'labels = 0 1 2 3' in command(page, f'zdb -l {disk}')
                pool.close()
                pool = playwright[engine].launch_persistent_context(empty)
                page = boot(pool, url, zfs=True)
                assert 'state: ONLINE' in command(page, 'zpool status')
                assert command(page, names).splitlines()[1:-1] == ['zones\tfilesystem\tnone']
                assert 'pool already exists' in command(page, 'zpool create -f zones c0t0d0')
                pool.close()
                print(engine, 'verified stock pool creation and restart')
        if os.environ.get('ZVOL'):
            volume = boot(context, url, zfs=True)
            expect(volume.locator('#diskStatus')).to_contain_text('Attached')
            expect(volume.locator('#steps')).to_contain_text('ZFS disk attached at /dev/dsk/c0t0d0')
            assert 'no pools available' in command(volume, 'zpool status')
            assert 'Created zones/browser' in command(volume, 'zvolctl create')
            assert 'Creation refused' in command(volume, 'zvolctl create')
            allocated = 'zpool list -Hp -o alloc zones'
            initial = int(command(volume, allocated).splitlines()[1])
            assert command(volume, 'zpool get -Hp -o value readonly zones').splitlines()[1] == 'on'
            assert 'no such pool' in command(volume, 'zpool status unrelated')
            sizes = 'zfs get -Hp -o value volsize,volblocksize zones/browser'
            assert command(volume, sizes).splitlines()[1:-1] == ['67108864', '8192']
            assert 'dataset does not exist' in command(volume, 'zfs list zones/missing')
            assert command(volume, 'zfs list -H -o name,type').splitlines()[1:-1] == [
                'zones\tfilesystem', 'zones/browser\tvolume']
            assert 'write=0' in command(volume, 'zvolctl write 8189 SmartOS; echo write=$?')
            assert 'Invalid snapshot name' in command(volume, 'zvolctl snapshot bad/name')
            assert 'snap=0' in command(volume, 'zvolctl snapshot first; echo snap=$?')
            assert 'write=0' in command(volume, 'zvolctl write 8189 browser; echo write=$?')
            assert 'snap=0' in command(volume, 'zvolctl snapshot second; echo snap=$?')
            assert 'Invalid clone name' in command(volume, 'zvolctl clone first bad/name')
            assert 'Snapshot not found' in command(volume, 'zvolctl clone missing dev')
            assert 'clone=0' in command(volume, 'zvolctl clone first dev; echo clone=$?')
            assert 'SmartOS' in command(volume, 'zvolctl -c dev read 8189 7')
            assert 'write=0' in command(volume, 'zvolctl -c dev write 8189 changed; echo write=$?')
            # Use a real binary excerpt with embedded NULs at the maximum
            # transfer size. Leave a sentinel outside the unaligned write.
            sample = 'dd if=/usr.lgz of=/tmp/sample bs=16384 count=64'
            assert 'load=0' in command(volume, sample + ' && zvolctl load 8196 /tmp/sample; echo load=$?')
            assert 'Cannot open input' in command(volume, 'zvolctl load 8189 /tmp/absent')
            assert 'seekable' in command(volume, 'zvolctl load 8189 /dev/null')
            assert 'seekable' in command(volume, 'echo x >> /tmp/sample; zvolctl load 8189 /tmp/sample')
            assert 'within the 64 MiB volume' in command(volume, 'zvolctl read 8196 1048577')
            used = int(command(volume, allocated).splitlines()[1])
            assert used > initial
            assert 'labels = 0 1 2 3' in command(volume, f'zdb -l {disk}')
            assert 'SmartOS' in command(reopened, read)
            context.close()
            context = playwright[engine].launch_persistent_context(profile)
            volume = boot(context, url, zfs=True)
            assert 'Creation refused' in command(volume, 'zvolctl create')
            status = command(volume, 'zpool status')
            assert 'pool: zones' in status and 'state: ONLINE' in status and 'c0t0d0' in status
            assert int(command(volume, allocated).splitlines()[1]) == used
            datasets = 'zfs list -H -o name,type,origin zones/browser zones/browser-dev'
            assert command(volume, datasets).splitlines()[1:-1] == [
                'zones/browser\tvolume\t-', 'zones/browser-dev\tvolume\tzones/browser@first']
            snaps = 'zfs list -H -r -t snapshot -o name zones/browser'
            assert sorted(command(volume, snaps).splitlines()[1:-1]) == [
                'zones/browser@first', 'zones/browser@second']
            clones = 'zfs get -H -o value clones zones/browser@first'
            assert command(volume, clones).splitlines()[1:-1] == ['zones/browser-dev']
            names = command(volume, 'zvolctl snapshots').splitlines()[1:-1]
            assert sorted(names) == ['first', 'second'], names
            assert command(volume, 'zvolctl clones').splitlines()[1:-1] == ['dev\tzones/browser@first']
            restore = 'zvolctl read 8196 1048576 > /tmp/restored'
            assert 'match=0' in command(volume, sample + ' && ' + restore +
                                        ' && cmp /tmp/restored /tmp/sample; echo match=$?')
            assert 'Clone already exists' in command(volume, 'zvolctl clone second dev')
            assert 'Clone not found' in command(volume, 'zvolctl -c missing write 8189 failure')
            assert 'changed' in command(volume, 'zvolctl -c dev read 8189 7')
            assert 'Snapshot already exists' in command(volume, 'zvolctl snapshot first')
            assert 'Snapshot not found' in command(volume, 'zvolctl read 8189 7 missing')
            assert 'SmartOS' in command(volume, 'zvolctl read 8189 7 first')
            assert 'browser' in command(volume, 'zvolctl read 8189 7 second')
            assert 'within the 64 MiB volume' in command(volume, 'zvolctl write 67108863 ab')
            assert 'browser' in command(volume, 'zvolctl read 8189 7')
            print(engine, 'verified isolated ZFS volume after browser restart')
        context.close()
    finally:
        server.shutdown()
