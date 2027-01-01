"""Validate the OPFS disk gate in a disposable browser context after make site."""
import os
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from tempfile import TemporaryDirectory
from threading import Thread

from playwright.sync_api import sync_playwright


# The real OPFS sync handles used by the guest need a dedicated worker.
probe = """
import {OpfsDisk} from './unkernel/core/opfs-disk.mjs';
import {opfsDiskDir} from './unkernel/web/opfs.mjs';
import {openStorage, diskIdentity, diskSize} from './boot/storage.mjs';

async function contents(dir) {
    const state = [];
    for (const name of (await dir.list()).sort()) {
        const f = await dir.open(name, false);
        try {
            const bytes = new Uint8Array(f.getSize());
            if (f.read(bytes, {at: 0}) !== bytes.length) throw Error('short read');
            state.push([name, [...bytes]]);
        } finally { f.close(); }
    }
    return JSON.stringify(state);
}

async function check(kind) {
    const name = 'smartos-copy-raw-' + crypto.randomUUID();
    const dir = await opfsDiskDir(name);
    if (kind !== 'orphan') {
        const disk = await OpfsDisk.open({...dir, open(file, create) {
            // Fail the first data write *after* the durable generation bump.
            if (kind === 'interrupt' && file === 'e0') throw Error('cut');
            return dir.open(file, create);
        }}, {name});
        try {
            await disk.format({identity:diskIdentity(name), size:diskSize});
            if (kind === 'interrupt') {
                try { await disk.write(0, [new Uint8Array([1])]); }
                catch (error) { if (error.message !== 'cut') throw error; }
                if (disk.header.gen !== 1 || disk.extents) throw Error('bad fixture');
            }
        } finally { disk.close(); }
    }
    if (kind !== 'interrupt') {
        const file = await dir.open(kind === 'orphan' ? 'e0' : kind, true);
        try {
            if (kind !== 'e1') file.write(new Uint8Array([1, 2, 3]), {at: 0});
            file.flush();
        } finally { file.close(); }
    }
    const before = await contents(dir);
    try {
        const disk = await openStorage(undefined, false, name);
        disk.close();
        throw Error('accepted ' + kind);
    } catch (error) {
        if (!error.message.includes('unrecognized SmartOS disk')) throw error;
    }
    if (await contents(dir) !== before) throw Error('changed ' + kind);
}

try {
    for (const kind of ['orphan', 'interrupt', 'foreign', 'e00', 'e512', 'e1'])
        await check(kind);
    const blank = await openStorage(undefined, true);
    if (blank.header.gen || blank.extents) throw Error('expected blank disk');
    blank.close();
    postMessage('ok');
} catch (error) { postMessage(error.message); }
"""

handler = partial(SimpleHTTPRequestHandler, directory='build/site')
with TemporaryDirectory() as profile, ThreadingHTTPServer(('127.0.0.1', 0), handler) as server, sync_playwright() as pw:
    Thread(target=server.serve_forever, daemon=True).start()
    browser = pw[os.environ.get('BROWSER', 'chromium')].launch_persistent_context(profile)
    try:
        page = browser.new_page()
        page.goto(f'http://127.0.0.1:{server.server_port}/')
        result = page.evaluate("""source => new Promise((resolve, reject) => {
            const blob = new Blob([source.replaceAll("from './", "from '" + location.href)],
                {type: 'text/javascript'});
            const worker = new Worker(URL.createObjectURL(blob), {type:'module'});
            worker.onmessage = e => { worker.terminate(); resolve(e.data); };
            worker.onerror = e => reject(Error(e.message));
        })""", probe)
        assert result == 'ok', result
        print('Preserved interrupted and unknown disks and opened a fresh blank disk')
    finally:
        browser.close()
        server.shutdown()
