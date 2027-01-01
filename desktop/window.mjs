// Window controls and local preferences stay independent of the running guest.
import {compatMaxMiB} from '../boot/continuations.mjs';
import {inspectDisks} from './disks.mjs';
import {validateWispUrl} from '../wisp.mjs';

const $ = id => document.getElementById(id);
const dialog = document.querySelector('dialog');
const win = $('window');
const modes = name => document.querySelector('input[name=' + name + ']:checked').value;

export const heapSize = () => 16 << Number($('heap').value);
export const directShell = () => modes('mode') === 'shell';
export const verbose = () => $('verbose').checked;

// Keep the next boot's relay in this page only. A dismissed or invalid
// draft must never switch the running guest or opt the next one in.
export let wispUrl = '';
export let dataDisk = false;
export function forgetDisk() {
    $('diskCopy').value = '';
    dataDisk = $('dataDisk').checked = $('zfsDisk').checked = false;
}
const enabled = $('wispEnabled'), relay = $('wispUrl');
function editNetwork() {
    relay.disabled = !enabled.checked;
    relay.removeAttribute('aria-invalid');
    $('wispError').hidden = true;
}
function resetSettings() {
    $('dataDisk').checked = dataDisk === true;
    $('zfsDisk').checked = dataDisk === 'zfs';
    $('diskCopy').value = typeof dataDisk === 'string' && dataDisk !== 'zfs' ? dataDisk : '';
    enabled.checked = Boolean(wispUrl);
    relay.value = wispUrl;
    editNetwork();
}
function saveSettings() {
    try {
        wispUrl = enabled.checked ? validateWispUrl(relay.value.trim()) : '';
    } catch {
        preferences('net');
        relay.setAttribute('aria-invalid', 'true');
        $('wispError').textContent = 'Enter a wss:// URL without credentials, a query or a fragment.' +
            (location.protocol === 'http:' ? ' A local relay can also use ws://localhost.' : '');
        $('wispError').hidden = false;
        relay.focus();
        return false;
    }
    dataDisk = $('diskCopy').value || ($('zfsDisk').checked ? 'zfs' : $('dataDisk').checked);
    return true;
}
$('dataDisk').onchange = () => { $('diskCopy').value = ''; if ($('dataDisk').checked) $('zfsDisk').checked = false; };
$('zfsDisk').onchange = () => { $('diskCopy').value = ''; if ($('zfsDisk').checked) $('dataDisk').checked = false; };
enabled.onchange = relay.oninput = editNetwork;
dialog.onclose = resetSettings;
resetSettings();

export function networkStatus(text = 'Guest network offline') {
    $('networkStatus').textContent = text;
    $('network').title = text;
    $('network').setAttribute('aria-label', text);
    $('network').classList.toggle('connected', text === 'Wisp connected');
}

function apply() {
    const size = heapSize() < 1024 ? heapSize() + ' MiB' : heapSize() / 1024 + ' GiB';
    $('size').value = size;
    $('heap').setAttribute('aria-valuetext', size);
    $('pixels').value = $('font').value + ' px';
    document.body.style.setProperty('--mono', $('font').value + 'px');
    document.body.classList.toggle('glass', $('glass').checked);
    document.body.classList.toggle('plain', !$('photo').checked);
    document.body.classList.toggle('dark', modes('theme') === 'dark');
}

export function limitHeap() {
    $('heap').max = Math.log2(compatMaxMiB / 16);
    document.querySelector('.marks span:last-child').textContent = compatMaxMiB / 1024 + ' GiB';
    $('compat').hidden = false;
    apply();
}

function preferences(id) {
    if (id === 'media') inspectDisks();
    for (const button of dialog.querySelectorAll('[data-panel]')) {
        const selected = button.dataset.panel === id;
        button.setAttribute('aria-pressed', selected);
        $(button.dataset.panel).hidden = !selected;
        if (selected) button.scrollIntoView({block:'nearest', inline:'nearest'});
    }
    dialog.querySelector('article').scrollTop = 0;
}

function settings(panel) {
    if (!dialog.open) dialog.showModal();
    preferences(panel);
}

export function show(id) {
    for (const button of win.querySelectorAll('[data-show]')) {
        const selected = button.dataset.show === id;
        button.setAttribute('aria-pressed', selected);
        $(button.dataset.show).hidden = !selected;
    }
    $('welcome').hidden = id !== 'screen' || $('choose').hidden;
    if (id === 'screen' && !$('command').form.hidden) $('command').focus();
}

function minimize(hidden) {
    win.hidden = hidden;
    $('restore').setAttribute('aria-pressed', !hidden);
    if (!hidden && !$('command').form.hidden) $('command').focus();
}

let position = {x:0, y:0};
function move(x, y) {
    const dx = Math.max(0, (win.parentNode.clientWidth - win.offsetWidth) / 2);
    const dy = Math.max(0, (win.parentNode.clientHeight - win.offsetHeight) / 2);
    position = {x:Math.max(-dx, Math.min(dx, x)), y:Math.max(-dy, Math.min(dy, y))};
    win.style.transform = 'translate(' + position.x + 'px,' + position.y + 'px)';
}
function maximize() {
    const large = win.classList.toggle('large');
    $('max').title = large ? 'Restore size' : 'Maximize';
    $('max').setAttribute('aria-label', $('max').title);
    move(position.x, position.y);
}
const title = $('titlebar');
title.onpointerdown = e => {
    if (e.button || e.target.closest('button') || win.classList.contains('large')) return;
    title.setPointerCapture(e.pointerId);
    const x = position.x - e.clientX, y = position.y - e.clientY;
    title.onpointermove = e => move(x + e.clientX, y + e.clientY);
};
title.onlostpointercapture = () => { title.onpointermove = null; };
title.ondblclick = e => { if (!e.target.closest('button')) maximize(); };
window.addEventListener('resize', () => move(0, 0));
$('min').onclick = () => minimize(true);
$('restore').onclick = () => minimize(!win.hidden);
$('max').onclick = maximize;
for (const button of win.querySelectorAll('[data-show]'))
    button.onclick = () => show(button.dataset.show);
for (const button of dialog.querySelectorAll('[data-panel]'))
    button.onclick = () => preferences(button.dataset.panel);
for (const [button, panel] of Object.entries({
    config:'machine', settings:'machine', about:'details', network:'net', storage:'media', whatsNew:'changes'
})) $(button).onclick = () => settings(panel);
$('close').onclick = () => dialog.close();
$('done').onclick = () => { if (saveSettings()) dialog.close(); };
export function applySettings() {
    if (!saveSettings()) return false;
    dialog.close();
    minimize(false);
    return true;
}
for (const [button, action] of [['reboot','restart'], ['change','open']]) {
    $(button).onclick = () => { if (applySettings()) $(action).click(); };
}
$('save').onclick = () => {
    const blob = new Blob([$('boot').textContent, '\n\n', $('trace').textContent], {type:'text/plain'});
    const link = document.createElement('a');
    link.href = URL.createObjectURL(blob);
    link.download = 'smartos-session.txt';
    link.click();
    setTimeout(() => URL.revokeObjectURL(link.href), 1000);
};
dialog.oninput = apply;
apply();

function clock() {
    const now = new Date();
    document.querySelector('time').textContent = now.toLocaleTimeString([], {
        hour:'numeric', minute:'2-digit'
    }) + '\n' + now.toLocaleDateString();
}
clock();
setInterval(clock, 10000);
