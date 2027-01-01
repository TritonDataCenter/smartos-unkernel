import {official, downloadRelease} from '../release.mjs';
import {rustTools} from '../rust-image.mjs';
import {savedImages, saveImage, readImage, removeImage} from './boot-cache.mjs';

const $ = id => document.getElementById(id);
const key = 'try-smartos.autoBoot';
const releases = [rustTools, official];
const selected = () => $('official').checked ? official : rustTools;
let saved = new Set(), active;

function preferred() {
    try { return localStorage.getItem(key); } catch { return null; }
}

function refresh() {
    const image = active || selected();
    const available = saved.has(image.url);
    $('demo').textContent = available ? 'Start saved image' : 'Download and start shell';
    $('quick').hidden = $('quickInfo').hidden = image !== rustTools || available;
    $('savedBoot').hidden = !available;
    $('autoBoot').checked = preferred() === image.url;
    $('cacheStatus').textContent = available
        ? 'Saved SmartOS ' + image.release + ' · ' + Math.round(image.length / 1048576) + ' MiB'
        : active ? 'Image in use for this session only.' : '';
}

$('official').onchange = refresh;
$('autoBoot').onchange = () => {
    try {
        if ($('autoBoot').checked) localStorage.setItem(key, (active || selected()).url);
        else localStorage.removeItem(key);
    } catch {
        refresh();
        $('cacheStatus').textContent = 'The browser could not save this preference.';
    }
};
$('removeBoot').onclick = async () => {
    const image = active || selected();
    try {
        await removeImage(image);
        saved.delete(image.url);
        refresh();
        if (preferred() === image.url) localStorage.removeItem(key);
        $('cacheStatus').textContent = 'Saved image removed. The current session and data disks are unchanged.';
    } catch {
        $('cacheStatus').textContent = 'Could not clear the saved image or its startup preference.';
    }
};

export async function checkSaved(allowAutoStart) {
    saved = await savedImages(releases);
    const choice = releases.find(image => image.url === preferred());
    const auto = choice && saved.has(choice.url) && allowAutoStart();
    if (auto) $('official').checked = choice === official;
    refresh();
    if (auto) $('demo').click();
}

export function localImage() {
    active = undefined;
    refresh();
    $('savedBoot').hidden = true;
    $('cacheStatus').textContent = 'Local images stay in this session only.';
}

export async function publicImage(signal, report) {
    const image = selected();
    let file;
    if (saved.has(image.url)) {
        report('Checking saved image…');
        try {
            file = await readImage(image, signal, report);
        } catch (error) {
            signal.throwIfAborted();
            saved.delete(image.url);
            refresh();
            throw error;
        }
    } else {
        file = await downloadRelease(signal, report, fetch, image);
        report('Saving image for next time…');
        if (await saveImage(image, file, signal)) saved.add(image.url);
    }
    signal.throwIfAborted();
    active = image;
    refresh();
    return file;
}
