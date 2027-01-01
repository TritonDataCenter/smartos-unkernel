// At worker startup the guest has no running processes and owns /var/tmp.
// Reserve one guest page for paths and data, then return it before exec.
const MiB = 1024 * 1024;
const page = 4096;
const chunk = 256 * 1024;
const create = 0x501; // illumos O_WRONLY | O_CREAT | O_EXCL
const encoder = new TextEncoder();

function validateName(name) {
    if (typeof name !== 'string' || !/^[A-Za-z0-9][A-Za-z0-9._-]{0,99}$/.test(name))
        throw Error('File names must start with a letter or digit and use up to 100 ASCII letters, digits, dots, underscores or hyphens.');
}

// Synchronous under the terminal scheduler lock. Copy each chunk before
// reusing the prompt's scratch buffer, including in shared-memory builds.
export function exportFile(sys, name) {
    validateName(name);
    const path = encoder.encode('/var/tmp/' + name + '\0');
    const buffer = new Uint8Array(sys.memory.buffer, Number(sys.completionBuffer()), 65536);
    const parts = [];
    for (let offset = 0; offset <= 8 * MiB; offset += buffer.length) {
        buffer.set(path);
        const n = sys.exportChunk(offset);
        if (n === -2) throw Error('File not found in /var/tmp.');
        if (n === -27) throw Error('Choose a file up to 8 MiB.');
        if (n < 0 || n > buffer.length) throw Error('Choose a readable regular file in /var/tmp.');
        if (n) parts.push(buffer.slice(0, n));
        if (n < buffer.length) return new Blob(parts, {type: 'application/octet-stream'});
    }
    throw Error('Choose a file up to 8 MiB.');
}

export function validateFiles(files, heapMiB) {
    if (!Array.isArray(files) && !(typeof FileList !== 'undefined' && files instanceof FileList))
        throw Error('Choose files to copy to /var/tmp.');
    if (!files.length) return;
    if (files.length > 8) throw Error('Choose up to 8 files.');
    if (!Number.isSafeInteger(heapMiB) || heapMiB <= 0)
        throw Error('Choose a valid kernel heap size.');
    const limit = Math.min(512, heapMiB / 2);
    const names = new Set();
    let total = 0;
    for (const file of files) {
        if (!(file instanceof Blob) || !Number.isSafeInteger(file.size) || file.size < 0)
            throw Error('Choose a local file.');
        const {name} = file;
        validateName(name);
        if (names.has(name)) throw Error('Duplicate file name ' + name + '.');
        names.add(name);
        total += file.size;
        if (total > limit * MiB)
            throw Error('Choose files totaling at most ' + limit + ' MiB for this heap.');
    }
}

async function copyFile(vm, sys, address, fd, source) {
    for (let start = 0; start < source.size; start += chunk) {
        const end = Math.min(start + chunk, source.size);
        const bytes = new Uint8Array(await source.slice(start, end).arrayBuffer());
        if (bytes.length !== end - start) throw Error('Incomplete read of ' + source.name + '.');
        const dst = new Uint8Array(vm.memory.buffer, address, page);
        for (let offset = 0; offset < bytes.length; offset += page) {
            const part = bytes.subarray(offset, offset + page);
            dst.set(part);
            if (sys.fileCall(4, fd, page, part.length) !== part.length)
                throw Error('Could not write /var/tmp/' + source.name + '. Check the guest heap size.');
        }
    }
}

export async function stageFiles(vm, sys, files, heapMiB) {
    validateFiles(files, heapMiB);
    if (!files.length) return;
    const batch = Array.from(files, file => ({file, path: '/var/tmp/' + file.name}));
    const address = Number(vm.map(BigInt(page), 6));
    if (!address) throw Error('Could not reserve a guest page for the selected files.');
    const setPath = path => new Uint8Array(vm.memory.buffer, address, page).set(encoder.encode(path + '\0'));
    const created = [];
    try {
        for (const {file, path} of batch) {
            setPath(path);
            const fd = sys.fileCall(5, page, create, 0o600);
            if (fd === -17) throw Error(path + ' already exists.');
            if (fd < 0) throw Error('Could not create ' + path + ' (errno ' + -fd + ').');
            created.push(path);
            let error;
            try {
                await copyFile(vm, sys, address, fd, file);
            } finally {
                error = sys.fileCall(6, fd);
            }
            if (error) throw Error('Could not close ' + path + '.');
        }
    } catch (error) {
        // Never unlink a name we failed to create, including a collision.
        for (const path of created) {
            setPath(path);
            sys.fileCall(10, page);
        }
        throw error;
    } finally {
        vm.unmap32(page, page);
    }
}
