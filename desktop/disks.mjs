import {readOpfsHeader} from '../unkernel/web/opfs.mjs';
import {diskIdentity, recoveryName} from '../boot/storage.mjs';

const $ = id => document.getElementById(id);
const copies = $('diskCopy'), status = $('backupStatus');
const mib = n => (n / 1048576).toFixed(1) + ' MiB';
const diskType = name => name.startsWith('smartos-copy-zfs-') ? 'ZFS' : 'Raw';

function add(name) {
    if (![...copies.options].some(option => option.value === name))
        copies.add(new Option(diskType(name) + ' copy · ' + name.slice(-8), name));
    copies.parentElement.hidden = false;
}

export async function inspectDisks() {
    try {
        const {usage, quota} = await navigator.storage.estimate();
        $('usage').textContent = mib(usage) + ' used of ' + mib(quota) + ' estimated site quota';
        $('capacity').max = quota;
        $('capacity').value = usage;
        $('capacity').hidden = false;
    } catch {
        $('usage').textContent = 'Browser storage estimate unavailable';
    }
    try {
        const dir = await (await navigator.storage.getDirectory()).getDirectoryHandle('kwdisk');
        for await (const name of dir.keys()) {
            if (!recoveryName(name)) continue;
            const info = await readOpfsHeader(name);
            if (info?.header?.complete && info.header.identity === diskIdentity(name)) add(name);
        }
    } catch {
        // First visit, unavailable storage or an unattached disk.
    }
}

copies.onchange = () => {
    if (copies.value) $('dataDisk').checked = $('zfsDisk').checked = false;
};
function busy(value) {
    $('exportDisk').disabled = $('importDisk').disabled = value;
}
function transfer(file) {
    const recovery = copies.value;
    const zfs = recovery ? diskType(recovery) === 'ZFS' : $('zfsDisk').checked;
    if (!file && !recovery && !zfs && !$('dataDisk').checked) {
        status.textContent = 'Select the disk to export above.';
        return;
    }
    const worker = new Worker('./boot/backup.mjs', {type:'module'});
    busy(true);
    status.textContent = file ? 'Checking backup…' : 'Reading disk…';
    function finish(message) {
        worker.terminate();
        status.textContent = message;
        busy(false);
        inspectDisks();
    }
    worker.onerror = () => finish('Disk transfer failed. Existing disks were preserved.');
    worker.onmessage = ({data}) => {
        if (data.progress) {
            status.textContent = data.progress;
        } else if (data.error) {
            finish(data.error);
        } else if (data.name) {
            add(data.name);
            copies.value = data.name;
            copies.onchange();
            finish('Imported as a separate copy. Reboot with a trusted image to attach it.');
        } else {
            const link = document.createElement('a');
            link.download = 'smartos-' + (zfs ? 'zfs' : 'raw') + '.smdisk';
            link.href = URL.createObjectURL(data.blob);
            link.click();
            setTimeout(() => URL.revokeObjectURL(link.href), 60000);
            finish('Backup prepared · ' + mib(data.blob.size));
        }
    };
    worker.postMessage({file, zfs, recovery});
}

$('exportDisk').onclick = () => transfer();
$('importDisk').onclick = () => {
    const input = document.createElement('input');
    input.type = 'file';
    input.accept = '.smdisk';
    input.onchange = () => { if (input.files[0]) transfer(input.files[0]); };
    input.click();
};
