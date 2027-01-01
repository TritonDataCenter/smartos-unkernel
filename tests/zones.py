"""Run with PI set to the trusted public release after make site.
Use a disposable browser profile and never operate on a populated disk.
"""
import base64
import hashlib
import json
import os
import re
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
    # The 64 KiB console may roll over while loading a fixture.
    sent = line + '; print result=$?'
    entry.fill(sent)
    entry.press('Enter')
    expect(entry).to_be_enabled(timeout=120000)
    data = out.text_content().rsplit(sent + '\n', 1)[1]
    print(line[:150], data[:420])
    result = data.split('result=')[-1].splitlines()[0]
    assert result.isdigit() and ((int(result) == 0) == success), data[-500:]
    return data


def check_history(output, action, dataset):
    events = [json.loads(line) for line in output.splitlines() if line.startswith('{')]
    assert len(events) == 1, output
    event = events[0]
    assert event['class'] == 'EC_zfs' and event['subclass'] == 'ESC_ZFS_history_event'
    assert event['publisher'] == 'zfs' and event['pid'] == 0
    data = event['data']
    assert data['pool_name'] == 'zones' and data['history_time'] > 0
    assert data['history_dsname'] == dataset and data['history_internal_name'] == action


def zone_event(output, subclass):
    events = [json.loads(line) for line in output.splitlines() if line.startswith('{')]
    assert len(events) == 1, output
    event = events[0]
    assert event['type'] == 'event' and event['publisher'] == 'libzonecfg'
    assert event['class'] == 'EC_zone' and event['subclass'] == subclass
    assert event['data']['zonename'] == 'demo' and event['data']['when'] > 0
    return event['pid']


def configure_zone(page):
    ready = command(page, '/usr/sbin/sysevent -rj EC_zone')
    assert json.loads(ready.splitlines()[0])['type'] == 'ready'
    # Never overwrite a preexisting index. The rest of this test uses
    # a disposable empty pool, too.
    command(page, 'mkdir -p /zones/etc /zones/var/run && mkdir /zones/etc/zones && '
            'cp /etc/zones/index /etc/zones/SUNW*.xml /zones/etc/zones/')
    output = command(page, 'zonecfg -R /zones -z demo "create -b; set zonepath=/zones/demo; '
                     'set brand=joyent; verify; commit; info"')
    uuid = re.search(r'uuid: ([a-f0-9-]{36})', output)[1]
    assert 'autoboot: false' in output
    # Stock libzonecfg links the existing XML before replacing it.
    creator = zone_event(output, 'ESC_zone_config_create')
    edit = command(page, 'zonecfg -R /zones -z demo "set autoboot=true; verify; commit"')
    assert zone_event(edit, 'ESC_zone_config_sync') != creator
    return uuid


def check_zone(page, uuid):
    info = command(page, 'zonecfg -R /zones -z demo info')
    assert 'zonepath: /zones/demo' in info and 'brand: joyent' in info and uuid in info
    assert 'autoboot: true' in info
    rows = command(page, 'zoneadm -R /zones list -cv')
    # zoneadm reports the stored path for complete index entries.
    # Older entries go through lookup_zone_info and include the root.
    assert re.search(r'-\s+demo\s+configured\s+(?:/zones)?/demo\s+joyent', rows)
    index = command(page, 'cat /zones/etc/zones/index')
    assert index.count('demo:configured:/demo:' + uuid) == 1
    live = command(page, 'zoneadm list -cv')
    assert re.search(r'0\s+global\s+running', live) and 'demo' not in live


def check_child(page):
    rows = command(page, 'zfs list -H -o name,type,version,mounted,mountpoint')
    assert 'zones/test\tfilesystem\t2\tyes\t/zones/test' in rows
    assert 'zones/unmounted\tfilesystem\t2\tno\tnone' in rows
    assert 'zones/test' in command(page, 'df -k /zones/test')
    assert 'child\nshort\n' in command(page, 'cat /zones/test/note /zones/note')
    listing = command(page, 'ls -la /zones/test')
    assert 'note' in listing and 'Invalid argument' not in listing


holder = 'zones/3ddca7c5-69f6-4de7-9a5d-b280954bfa19-partial'


def stage_image(page):
    # Guest libzpool dmu_send("zones/source@before") with one "test"
    # file containing "success\n". Transport the real stream via ksh.
    fixture = Path(__file__).with_name('source-before.zfs.gz.b64')
    data = base64.b64decode(fixture.read_bytes())
    for i in range(0, len(data), 150):
        octets = ''.join(f'\\0{v:03o}' for v in data[i:i + 150])
        command(page, f"printf '%b' '{octets}' >> /tmp/fixture.gz")
    return data


def install_image(page):
    data = base64.b64decode(Path(__file__).with_name('source-before.zfs.gz.b64').read_bytes())
    uuid = holder.removeprefix('zones/').removesuffix('-partial')
    manifest = json.dumps({
        'v': 2, 'uuid': uuid, 'owner': '00000000-0000-0000-0000-000000000000',
        'type': 'zone-dataset', 'os': 'smartos', 'name': 'fixture', 'version': '1.0.0',
        'state': 'active', 'public': True, 'disabled': False,
        'files': [{'sha1': hashlib.sha1(data).hexdigest(), 'size': len(data), 'compression': 'gzip'}]
    })
    page.locator('#storage').click()
    base = '2f1dc911-6401-4fa4-8e9d-67ea2e39c271'
    url = 'https://images.smartos.org/images/' + base
    expect(page.locator('#baseManifest')).to_have_attribute('href', url)
    expect(page.locator('#baseDataset')).to_have_attribute('href', url + '/file')
    # Confirm both conventional and default browser names, then install
    # the small fixture under the extensionless names used by IMGAPI.
    for meta, payload in [('image.json', 'fixture.gz'), (base, 'file')]:
        with page.expect_file_chooser() as picker:
            page.locator('#pickFiles').click()
        picker.value.set_files([
            {'name': payload, 'mimeType': 'application/gzip', 'buffer': data},
            {'name': meta, 'mimeType': 'application/json', 'buffer': manifest.encode()}
        ])
        line = page.locator('#installCommand').text_content().splitlines()[0]
        assert line == f'imgadm install -m /var/tmp/{meta} -f /var/tmp/{payload}'
    page.locator('#copyFiles').click()
    expect(page.locator('#steps')).to_contain_text('Copied to /var/tmp', timeout=90000)
    expect(page.locator('#command')).to_be_focused(timeout=90000)
    assert page.locator('#installCommand').text_content().splitlines()[0] == line
    command(page, line)
    check_image_metadata(page)


def check_image_metadata(page):
    uuid = holder.removeprefix('zones/').removesuffix('-partial')
    listing = command(page, 'imgadm list')
    assert re.search(rf'{uuid}\s+fixture\s+1\.0\.0\s+smartos', listing), listing
    data = command(page, 'imgadm get ' + uuid)
    info = json.loads(data.split('result=')[0])
    assert info['manifest']['uuid'] == uuid
    assert info['manifest']['name'] == 'fixture'
    assert info['manifest']['version'] == '1.0.0'
    assert info['zpool'] == 'zones'


def receive_image(page):
    stage_image(page)
    command(page, 'gzip -dc /tmp/fixture.gz >/tmp/stream')
    command(page, 'zfs receive -u zones/target </tmp/stream')
    command(page, 'zfs receive -u zones/target </tmp/stream', success=False)
    command(page, 'zfs receive -Fu zones/test </tmp/stream', success=False)
    command(page, 'cp /tmp/stream /tmp/bad && printf x | dd of=/tmp/bad bs=1 seek=2700 conv=notrunc')
    failure = command(page, 'zfs receive -u zones/bad </tmp/bad', success=False)
    assert 'checksum mismatch' in failure
    command(page, 'zfs list zones/bad', success=False)
    # Even a short producer must release the helper on failure.
    command(page, 'dd if=/tmp/stream bs=1024 count=2 2>/dev/null | zfs receive -u zones/short', success=False)
    command(page, 'zfs list zones/short', success=False)
    command(page, 'cat /tmp/stream | zfs receive -u zones/test/image', success=False)
    command(page, f'zfs create -o canmount=noauto -o quota=3697202791 {holder}')
    command(page, f'cat /tmp/stream | zfs receive -u {holder}/image')
    # dmu_send on a file produced by printf '%1212416s' success.
    # Its stream crosses the 1 MiB pipe and the 64 KiB helper buffer.
    data = base64.b64decode(Path(__file__).with_name('large.zfs.gz.b64').read_bytes())
    for i in range(0, len(data), 300):
        octets = ''.join(f'\\0{v:03o}' for v in data[i:i + 300])
        command(page, f"printf '%b' '{octets}' >> /tmp/large.gz")
    command(page, 'gzip -dc /tmp/large.gz | zfs receive -u zones/large')


def check_received(page):
    staged = command(page, f'zfs list -H -o name,canmount,mounted,mountpoint {holder}/image')
    assert f'{holder}/image\tnoauto\tno\t/{holder}/image' in staged
    command(page, 'zfs clone zones/large@before zones/expanded')
    assert '52193529 1212416 ' in command(page, 'cksum /zones/expanded/test')
    rows = command(page, 'zfs list -H -o name,mounted,mountpoint zones/target')
    assert 'zones/target\tno\tnone' in rows
    guid = command(page, 'zfs get -Hp -o value guid zones/target@before')
    assert '4431355090979149383\n' in guid
    command(page, 'zfs clone zones/target@before zones/extracted')
    assert 'success\nresult=0' in command(page, 'cat /zones/extracted/test')


def finish_image(page):
    # Exercise the stock ZFS commands issued by Rust imgadm after receive.
    source, target = holder + '/image', holder.removesuffix('-partial')
    command(page, f'zfs rename {source}@before {source}@final')
    command(page, f'zfs mount {source}')
    assert 'success\n' in command(page, f'cat /{source}/test')
    command(page, f'zfs rename {source} zones/wrong', success=False)
    command(page, f'zfs rename {source} {target}')
    assert 'success\n' in command(page, f'cat /{target}/test')
    command(page, f'zfs destroy -r {holder}')


def check_final_image(page):
    target = holder.removesuffix('-partial')
    command(page, f'zfs list {holder}', success=False)
    assert '4431355090979149383\n' in command(page, f'zfs get -Hp -o value guid {target}@final')
    command(page, f'zfs clone {target}@final zones/instance')
    assert 'success\n' in command(page, 'cat /zones/instance/test')


def check_snapshots(page, received=False):
    snaps = command(page, 'zfs list -H -t snapshot -o name')
    expected = {
        'zones@tree', 'zones/test@first', 'zones/test@tree', 'zones/unmounted@tree'}
    if received:
        expected.update({'zones/target@before', f'{holder}/image@before', 'zones/large@before'})
    assert set(snaps.split('result=')[0].splitlines()) == expected
    values = command(page, 'zfs get -Hp -o value createtxg zones@tree zones/test@tree zones/unmounted@tree')
    groups = values.split('result=')[0].splitlines()
    assert len(groups) == 3 and len(set(groups)) == 1 and int(groups[0]) > 0


def check_snapshot_views(page):
    control = '/zones/test/.zfs/snapshot'
    saved = control + '/first/sub/deep/sample'
    assert set(command(page, f'ls -1 {control}').split('result=')[0].splitlines()) == {'first', 'tree'}
    data = command(page, f'cat {saved} {control}/tree/sub/deep/sample /zones/test/sub/deep/sample')
    assert 'before\nafter\nafter\n' in data
    assert 'short\nresult=0' in command(page, 'cat /zones/.zfs/snapshot/tree/note')
    assert 'Read-only file system' in command(page, f'print blocked >> {saved}', success=False)
    command(page, f'rm -f {saved}', success=False)
    command(page, f'mkdir {control}/first/new', success=False)
    command(page, f'mv /zones/test/sub/deep/sample {control}/first/sub', success=False)
    assert 'before\nafter\n' in command(page, f'cat {saved} /zones/test/sub/deep/sample')


def check_clone(page):
    assert 'zones/test@first' in command(page, 'zfs get -H -o value origin zones/recovered')
    assert 'zones/recovered' in command(page, 'zfs get -H -o value clones zones/test@first')
    contents = command(page, 'cat /zones/test/sample /zones/recovered/sample')
    assert 'updated\nindependent\n' in contents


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
        zone = configure_zone(page) if os.environ.get('ZONECFG') else None
        if zone:
            check_zone(page, zone)
        check_pool(page)
        command(page, 'print first > /zones/note')
        command(page, 'print second >> /zones/note')
        assert 'first\nsecond\n' in command(page, 'cat /zones/note')
        command(page, 'print short > /zones/note')
        command(page, 'cp /usr/bin/cmp /zones/binary')
        command(page, 'cmp /zones/binary /usr/bin/cmp')
        command(page, 'zfs create zones/note', success=False)
        command(page, 'zfs list zones/note', success=False)
        assert 'short\nresult=0' in command(page, 'cat /zones/note')
        history = os.environ.get('ZFS_HISTORY')
        if history:
            ready = command(page, '/usr/sbin/sysevent -rj EC_zfs ESC_ZFS_history_event')
            assert json.loads(ready.splitlines()[0])['type'] == 'ready'
        created = command(page, 'zfs create zones/test')
        if history:
            check_history(created, 'create', 'zones/test')
        command(page, 'zfs create zones/test/nested', success=False)
        command(page, 'zfs list zones/test/nested', success=False)
        command(page, 'zfs create -o mountpoint=none zones/unmounted')
        duplicate = command(page, 'zfs create zones/test', success=False)
        assert 'ESC_ZFS_history_event' not in duplicate
        command(page, 'zfs create -o compression=on zones/invalid', success=False)
        command(page, 'zfs list zones/invalid', success=False)
        command(page, 'print child > /zones/test/note')
        check_child(page)
        command(page, 'cd /zones/test && zfs unmount zones/test', success=False)
        command(page, 'cd / && zfs unmount zones/test')
        command(page, 'cat /zones/test/note', success=False)
        command(page, 'zfs mount -o ro zones/test')
        command(page, 'print blocked >> /zones/test/note', success=False)
        command(page, 'zfs unmount zones/test && zfs mount zones/test')
        command(page, 'mkdir -p /zones/test/sub/deep')
        command(page, 'print before > /zones/test/sub/deep/sample')
        command(page, 'print original > /zones/test/sample')
        command(page, 'zfs snapshot zones/test@first')
        command(page, 'print updated > /zones/test/sample')
        command(page, 'print after > /zones/test/sub/deep/sample')
        conflict = command(page, 'zfs snapshot -r zones@first', success=False)
        assert 'zones/test@first' in conflict and 'already exists' in conflict
        command(page, 'zfs snapshot -o demo:note=bad zones/test@invalid', success=False)
        command(page, 'zfs snapshot -r zones@tree')
        check_snapshots(page)
        check_snapshot_views(page)
        command(page, 'zfs clone zones/test@first zones/note', success=False)
        command(page, 'zfs list zones/note', success=False)
        cloned = command(page, 'zfs clone zones/test@first zones/recovered')
        if history:
            check_history(cloned, 'clone', 'zones/recovered')
        assert 'original\nresult=0' in command(page, 'cat /zones/recovered/sample')
        command(page, 'print independent > /zones/recovered/sample')
        command(page, 'zfs clone zones/test@first zones/recovered', success=False)
        check_clone(page)
        receive = bool(os.environ.get('ZFS_RECEIVE'))
        if receive:
            receive_image(page)
        command(page, 'zpool create zones c0t0d0', success=False)
        context.close()
        context = engine.launch_persistent_context(profile)
        page = boot(context, url)
        if zone:
            check_zone(page, zone)
        check_pool(page)
        assert 'short\nresult=0' in command(page, 'cat /zones/note')
        assert 'binary' in command(page, 'ls -la /zones')
        command(page, 'cmp /zones/binary /usr/bin/cmp')
        check_child(page)
        check_snapshots(page, receive)
        if receive:
            check_received(page)
            finish_image(page)
            context.close()
            context = engine.launch_persistent_context(profile)
            page = boot(context, url)
            check_final_image(page)
        elif os.environ.get('IMGADM_INSTALL'):
            install_image(page)
            context.close()
            context = engine.launch_persistent_context(profile)
            page = boot(context, url)
            check_image_metadata(page)
            check_final_image(page)
        check_snapshot_views(page)
        command(page, 'cp /zones/test/.zfs/snapshot/first/sub/deep/sample /zones/test/sub/deep/sample')
        assert 'before\nresult=0' in command(page, 'cat /zones/test/sub/deep/sample')
        check_clone(page)
        print('Verified stock pool creation and mounted files after cold restart')
        context.close()
    finally:
        server.shutdown()
