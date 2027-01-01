import {validateFiles} from './boot/stage.mjs';
import {applySettings, dataDisk, forgetDisk, limitHeap, directShell, heapSize, networkStatus, show, verbose, wispUrl} from './desktop/window.mjs';

import {activityMonitor} from './desktop/monitor.mjs';
import {terminalTabs} from './desktop/tabs.mjs';
import {preview} from './desktop/preview.mjs';
import {checkSaved, localImage, publicImage} from './desktop/startup.mjs';

const $ = id => document.getElementById(id);
const input = document.querySelector('input[type=file]');
const command = $('command'), form = command.form;
const screen = $('screen');
let stop, file, transfer;

// A browser can discard the whole page during startup without delivering
// a worker or fetch error. Keep only a flag, scoped to this tab.
function markStartup(active) {
    const key = 'try-smartos.starting';
    try {
        const previous = sessionStorage.getItem(key);
        if (active) sessionStorage.setItem(key, '1');
        else sessionStorage.removeItem(key);
        return previous;
    } catch {
        // Storage is optional, including in private browsing.
    }
}

new ResizeObserver(() => {
    if (!form.hidden && !screen.hidden) screen.scrollTop = screen.scrollHeight;
}).observe(screen);

function step(text, busy = false) {
    const status = document.createElement('span');
    status.textContent = busy ? '[ .. ] ' : '[ OK ] ';
    if (busy) status.className = 'busy';
    $('steps').append(status, text + '\n');
}

// Only this explicit reboot shares selected files with the current image.
// Closing Settings, changing images and normal restarts discard the batch.
let selected = [];
const install = $('installCommand'), example = install.textContent;
let sessionExample = example;
function installExample(files) {
    // IMGAPI also serves the two files under literal UUID and "file" names.
    const id = $('baseManifest').pathname.split('/').pop();
    const manifest = files.find(f => f.name === id || /\.json$/i.test(f.name));
    const dataset = files.find(f => f.name === 'file' || /\.gz$/i.test(f.name));
    if (files.length !== 2 || !manifest || !dataset) return example;
    // Only interpolate portable file names accepted by the worker.
    try { validateFiles(files, heapSize()); } catch { return example; }
    return 'imgadm install -m /var/tmp/' + manifest.name + ' -f /var/tmp/' +
        dataset.name + '\nimgadm list';
}
const guestFile = $('guestFile'), prepare = $('prepareFile'), save = $('saveFile');
let downloadId = 0;
function clearDownload() {
    downloadId++;
    if (!save.hidden) URL.revokeObjectURL(save.href);
    save.hidden = true;
    save.removeAttribute('href');
    $('saveStatus').textContent = '';
    prepare.disabled = !prepare.onclick || !guestFile.value;
}
guestFile.oninput = clearDownload;
function receiveFile({id, name, blob, error}) {
    if (id !== downloadId) return;
    prepare.disabled = false;
    if (error) {
        $('saveStatus').textContent = error;
        return;
    }
    save.download = name;
    save.href = URL.createObjectURL(blob);
    save.textContent = 'Download ' + name + ' (' + blob.size + ' bytes)';
    save.hidden = false;
}
function resetFiles() {
    guestFile.value = '';
    clearDownload();
    selected = [];
    install.textContent = sessionExample;
    $('copyFiles').disabled = true;
    $('fileStatus').textContent = '';
}
document.querySelector('dialog').addEventListener('close', resetFiles);
$('pickFiles').onclick = () => {
    const picker = document.createElement('input');
    picker.type = 'file';
    picker.multiple = true;
    picker.onchange = () => {
        resetFiles();
        if (!picker.files.length) return;
        selected = Array.from(picker.files);
        install.textContent = installExample(selected);
        $('fileStatus').textContent = selected.map(f => f.name).join(', ');
        $('copyFiles').disabled = false;
    };
    picker.click();
};
$('copyFiles').onclick = () => {
    if (!selected.length || !file) return;
    if (!directShell()) {
        $('fileStatus').textContent = 'Select the shell in Machine before copying files.';
        return;
    }
    try {
        validateFiles(selected, heapSize());
    } catch (e) {
        $('fileStatus').textContent = e.message;
        return;
    }
    const batch = selected;
    if (applySettings()) run(true, batch);
};

function run(interactive = false, batch = []) {
    sessionExample = installExample(batch);
    resetFiles();
    $('localFiles').hidden = !file;
    cancelTransfer();
    stop?.();
    preview.reset();
    const diskError = $('diskError');
    diskError.hidden = true;
    function diskStatus(label, status) {
        $('storage').querySelector('span').textContent = label;
        $('diskStatus').textContent = $('storage').title = status;
    }
    const isVolume = dataDisk === 'zfs' || String(dataDisk).startsWith('smartos-copy-zfs-');
    const diskLabel = isVolume ? 'ZFS disk' : 'Raw disk';
    let attached = false;
    diskStatus('In memory', file && dataDisk ? 'Opening disk…' : 'No data disk attached');
    const networkError = $('networkError');
    networkError.hidden = true;
    networkError.textContent = '';
    networkStatus(file && wispUrl ? 'Connecting to Wisp…' : undefined);
    const inspect = $('inspect');
    inspect.hidden = true;
    let history = [];
    const matches = $('matches');
    let request = 0, caret;
    function clearMatches() {
        request++;
        matches.textContent = '';
    }
    clearMatches();
    command.oninput = () => { clearMatches(); command.setCustomValidity(''); };
    let diagnostic = false;
    let cursor = 0, current = 'boot', timer, started = false, progress;
    $('terminal').hidden = form.hidden = true;
    $('choose').hidden = Boolean(file);
    $('filename').textContent = file ? file.name + ' · ' + (file.size / 1048576).toFixed(1) + ' MiB' : 'No image selected';
    $('shell').disabled = !file || interactive;
    $('output').textContent = command.value = $('steps').textContent = $('message').textContent = '';
    $('message').className = '';
    $('state').textContent = 'Starting';
    $('boot').textContent = 'Starting illumos…';
    $('trace').textContent = file ? 'Waiting for boot_ufs…' : 'Waiting for a UFS boot archive…';
    show('screen');
    const worker = new Worker('./boot/worker.mjs', {type:'module'});
    preview.connect((port, target, json) => worker.postMessage({requestPreview: port, target, json}));
    const detailed = verbose(), heap = heapSize();
    const monitor = activityMonitor(worker, heap);

    const interrupt = $('interrupt');
    interrupt.hidden = true;
    interrupt.onclick = () => {
        interrupt.disabled = true;
        worker.postMessage({pty: tabs.id, interrupt: true});
    };
    function onInterrupt(event) {
        if (interrupt.hidden || !['c', 'z'].includes(event.key) || !event.ctrlKey || event.metaKey ||
            event.altKey || event.shiftKey || getSelection().toString() ||
            document.querySelector('dialog').open) return;
        event.preventDefault();
        if (event.key === 'z') worker.postMessage({pty: tabs.id, interrupt: 'suspend'});
        else interrupt.click();
    }
    document.addEventListener('keydown', onInterrupt);
    let commandDeadline = 0, transferLimit = 0;
    function startWatchdog() {
        const now = performance.now();
        transferLimit = now + 40 * 60000;
        return now + 180000;
    }
    function arm() {
        clearTimeout(timer);
        const budget = commandDeadline ? Math.min(30000, commandDeadline - performance.now()) :
            (interactive ? 30000 : 60000);
        timer = setTimeout(() => fail('Guest timed out'), Math.max(0, budget));
    }
    const tabs = terminalTabs(worker, () => ({history, cursor}), tab => {
        clearTimeout(timer);
        clearMatches();
        command.setCustomValidity('');
        history = tab.history ?? [];
        cursor = tab.cursor ?? 0;
        commandDeadline = tab.busy ? startWatchdog() : 0;
        if (tab.busy) arm();
    });
    function finish(status) {
        monitor.finish();
        tabs.finish();
        clearTimeout(timer);
        if (file && status) markStartup(false);
        if (file && dataDisk) diskStatus('In memory', 'Disk detached');
        worker.onmessage = worker.onerror = form.onsubmit = command.onkeydown = null;
        document.removeEventListener('keydown', onInterrupt);
        interrupt.hidden = true;
        interrupt.onclick = null;
        preview.connect();
        prepare.onclick = null;
        clearDownload();
        worker.terminate();
        if (networkError.hidden) networkStatus();
        inspect.hidden = true;
        inspect.onclick = null;
        form.hidden = true;
        $('state').textContent = status;
        $('shell').disabled = !file;
        stop = undefined;
    }
    function fail(message) {
        $(current).textContent = message;
        if (current === 'boot') $('trace').textContent = 'Linker test skipped.';
        $('message').textContent = message;
        $('message').className = 'error';
        if (!file) $('welcome').hidden = true;
        screen.scrollTop = screen.scrollHeight;
        finish('Stopped');
    }
    command.onkeydown = event => {
        if (event.isComposing || event.ctrlKey || event.altKey || event.metaKey) return;
        if (event.key === 'Escape') return clearMatches();
        if (event.key === 'Tab' && !event.shiftKey) {
            if (command.selectionStart !== command.selectionEnd) return;
            event.preventDefault();
            caret = command.selectionStart;
            worker.postMessage({pty: tabs.id, completion: {id: ++request, prefix: command.value.slice(0, caret)}});
            return;
        }
        if (!['ArrowDown','ArrowUp'].includes(event.key)) return;
        clearMatches();
        event.preventDefault();
        cursor = Math.min(history.length, Math.max(0, cursor + (event.key === 'ArrowUp' ? -1 : 1)));
        command.value = history[cursor] ?? '';
    };
    form.onsubmit = event => {
        event.preventDefault();
        if (command.disabled) return;
        if (new TextEncoder().encode(command.value).length > 4095) {
            command.setCustomValidity('Use at most 4095 bytes per line.');
            command.reportValidity();
            return;
        }
        if (command.value && history.at(-1) !== command.value) history.push(command.value);
        cursor = history.length;
        clearMatches();
        command.disabled = true;
        commandDeadline = startWatchdog();
        $('state').textContent = 'Running command';
        worker.postMessage({pty: tabs.id, line: command.value, preview: preview.takePort()});
        command.value = '';
        arm();
    };
    worker.onerror = event => fail(event.message || 'Could not load the startup worker.');
    worker.onmessage = ({data}) => {
        if (data.processes) return monitor.receive(data);
        if (data.preview) return preview.receive(data.preview);
        if (data.download) return receiveFile(data.download);
        if (data.compat) return limitHeap();
        if (data.diskError) {
            diskError.hidden = false;
            diskError.textContent = data.diskError;
            diskStatus('Disk error', data.diskError);
            return;
        }
        if (data.diskUsed != null) {
            attached = diskError.hidden;
            if (attached) diskStatus(diskLabel,
                'Attached · ' + diskLabel + ' · c0t0d0 · ' + (data.diskUsed < 1048576 ? data.diskUsed + ' bytes' :
                    (data.diskUsed / 1048576).toFixed(2) + ' MiB') + ' stored in this browser (OPFS)');
            return;
        }
        if (typeof data.network === 'string') {
            networkStatus(data.network);
            const failed = /failed|unavailable|disconnected|error/i.test(data.network);
            networkError.hidden = !failed;
            networkError.textContent = failed ? data.network + '. Check Settings → Network.' : '';
            if (failed) screen.scrollTop = screen.scrollHeight;
            return;
        }
        if (interactive && !diagnostic && tabs.receive(data)) return;
        if (data.live || data.instructions) {
            if (commandDeadline) {
                if (data.transferred)
                    commandDeadline = Math.min(transferLimit, performance.now() + 180000);
                interrupt.hidden = !data.live;
                $('output').textContent = data.output;
                screen.scrollTop = screen.scrollHeight;
                if (data.instructions) $('state').textContent = 'Running · ' + data.instructions / 1000000n + 'M instructions';
                arm();
            }
            return;
        }
        if (data.completion) {
            const {id, suffix, hint} = data.completion;
            if (id !== request || command.disabled || caret !== command.selectionStart ||
                caret !== command.selectionEnd || document.activeElement !== command) return;
            if (suffix) command.setRangeText(suffix, caret, caret, 'end');
            matches.textContent = hint;
            matches.scrollTop = 0;
            screen.scrollTop = screen.scrollHeight;
            return;
        }
        if (data.failed) return fail(data.text);
        if (diagnostic && data.target === 'trace' && !data.done) {
            arm();
            return;
        }
        $(data.target).textContent = data.text;
        if (data.target === 'boot' && !started) {
            started = true;
            step('Started illumos on WebAssembly');
            step('Initialized CPU 0 and ' + heap + ' MiB kernel heap');
            if (file) step('Loaded ' + file.name);
            if (attached) step(diskLabel + ' attached at /dev/dsk/c0t0d0');
            if (detailed) $('steps').append(data.text + '\n');
        }
        if (data.output != null) {
            $('terminal').hidden = false;
            $('output').textContent = data.output;
        }
        if (data.inspect) {
            clearTimeout(timer);
            progress?.remove();
            $('state').textContent = data.inspect;
            const reason = data.inspect === 'Console login' ?
                'SmartOS reached the login prompt. This preview pauses before sign-in.' :
                data.inspect === 'Maintenance' ?
                'Boot stopped at maintenance. Login is unavailable.' : 'Boot stopped at ' + data.inspect + '.';
            $('message').textContent = reason + ' Inspect the mounted files and service logs in a local developer shell.';
            inspect.hidden = false;
            inspect.onclick = () => {
                inspect.hidden = true;
                interactive = diagnostic = true;
                $('vmLinks').hidden = !data.inventory;
                $('shell').disabled = true;
                $('state').textContent = 'Opening shell';
                $('message').textContent = '';
                arm();
                worker.postMessage({inspect: true});
            };
            screen.scrollTop = screen.scrollHeight;
            return;
        }
        if (data.done) {
            if (!file) return finish('Waiting for image');
            progress?.remove();
            $('message').textContent = data.summary;
            if (!interactive) $('message').append('\nOpen Trace for details or start a separate shell.');
            screen.scrollTop = screen.scrollHeight;
            return finish(data.exited ? 'Exited' : 'Stopped');
        }
        current = 'trace';
        if (!interactive && data.target === 'trace') {
            if (data.text.startsWith('Completed door calls')) {
                if (!progress) {
                    progress = document.createElement('div');
                    $('steps').append(progress);
                }
                progress.textContent = '[ .. ] ' + data.text.split('\n')[0];
            } else step(data.text, true);
            $('state').textContent = 'Starting services';
            arm();
        }
        if (data.waiting) {
            interrupt.hidden = true;
            interrupt.disabled = false;
            commandDeadline = 0;
            clearTimeout(timer);
            if (form.hidden) {
                monitor.enable();
                markStartup(false);
                if (interactive && !diagnostic) {
                    prepare.onclick = () => {
                        clearDownload();
                        prepare.disabled = true;
                        $('saveStatus').textContent = 'Reading file…';
                        worker.postMessage({download: {id: downloadId, name: guestFile.value}});
                    };
                    clearDownload();
                }
                if (batch.length) {
                    step('Copied to /var/tmp · ' + batch.map(f => f.name).join(', '));
                    batch = [];
                }
                const mode = diagnostic ? 'boot diagnostics' : 'standalone session';
                const isa = data.bits === 64 ? 'amd64' : 'i386';
                if (data.cpuMode) step(data.cpuMode);
                step('Korn shell · ' + isa + ' · ' + mode);
            }
            $('state').textContent = 'Shell ready';
            if (!diagnostic) $('trace').textContent = 'Korn shell is waiting for input.';
            form.hidden = command.disabled = false;
            if (!screen.hidden && !document.querySelector('dialog').open) command.focus();
        }
        screen.scrollTop = screen.scrollHeight;
    };
    arm();
    stop = finish;
    const pair = new URLSearchParams(location.search).get('cpus') === '2';
    worker.postMessage({file, shell: interactive, heap, wispUrl, dataDisk, pair, batch});
}

function cancelTransfer(message = '') {
    // Reloading can reject fetch before pagehide. Keep the flag on
    // failure, but clear it for explicit cancellation or a local image.
    if (transfer && !message) markStartup(false);
    transfer?.abort();
    transfer = undefined;
    $('download').textContent = message;
    $('official').disabled = false;
    $('demo').disabled = false;
    $('cancel').hidden = true;
}

$('cancel').onclick = () => cancelTransfer();
$('demo').onclick = async () => {
    const controller = transfer = new AbortController();
    const report = message => {
        if (controller === transfer) $('download').textContent = message;
    };
    $('official').disabled = true;
    $('demo').disabled = true;
    $('cancel').hidden = false;
    markStartup(true);
    report('Connecting to SmartOS…');
    try {
        await cacheReady;
        controller.signal.throwIfAborted();
        const image = await publicImage(controller.signal, report);
        if (controller !== transfer) return;
        transfer = undefined;
        file = image;
    } catch (error) {
        if (controller === transfer) cancelTransfer(error.message + '. Retry or use a local image.');
        return;
    }
    run(true);
};

function load(image) {
    if (!image) return;
    if (file) forgetDisk();
    file = image;
    localImage();
    run(directShell());
}
input.onchange = () => { load(input.files[0]); input.value = ''; };
$('pick').onclick = $('open').onclick = () => input.click();
$('restart').onclick = () => run(file && directShell());
$('shell').onclick = () => run(true);
screen.onclick = () => { if (!form.hidden && !getSelection().toString()) command.focus(); };
window.ondragover = event => {
    event.preventDefault();
    if (!document.querySelector('dialog').open) document.body.classList.add('drag');
};
window.ondragleave = event => { if (!event.relatedTarget) document.body.classList.remove('drag'); };
window.ondrop = event => {
    event.preventDefault();
    document.body.classList.remove('drag');
    if (!document.querySelector('dialog').open) load(event.dataTransfer.files[0]);
};
run();
const interrupted = markStartup(false);
const cacheReady = checkSaved(() => !interrupted && !transfer && !file && !document.querySelector('dialog').open);
if (interrupted) {
    $('download').textContent = 'Startup was interrupted. Check your connection, close other tabs to free memory, and try again.';
}
