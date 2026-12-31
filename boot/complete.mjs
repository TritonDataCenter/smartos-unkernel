// No shell evaluation, synthetic Enter or guest memory writes. The kernel
// supplies names from the currently mounted UFS volumes at the input prompt.
const builtins = 'alias bg break cd command continue echo eval exec exit export false fc fg getopts history jobs kill let print printf pwd read return set shift test time trap true type typeset ulimit umask unalias unset wait whence'.split(' ');
const encoder = new TextEncoder(), decoder = new TextDecoder();

function lookup(kernel, path, directory) {
    const bytes = encoder.encode(path + '\0');
    if (bytes.length > 1024) return directory ? [] : 0;
    const buffer = new Uint8Array(kernel.memory.buffer, Number(kernel.completionBuffer()), 65536);
    buffer.set(bytes);
    const result = kernel.completionLookup(Number(directory));
    if (!directory) return Math.max(0, result);
    return result > 0 ? decoder.decode(buffer.subarray(0, result - 1)).split('\0') : [];
}

export function complete(kernel, prefix) {
    const segment = prefix.split(/[;|&]/).at(-1).trimStart();
    const word = segment.split(/\s/).at(-1);
    const slash = word.lastIndexOf('/') + 1;
    const dir = word.slice(0, slash), base = word.slice(slash);
    const command = !dir && word === segment;
    const dirs = command ? ['/sbin/', '/usr/bin/', '/usr/sbin/'] : [dir];
    const names = new Set();
    const cd = /^cd\s/.test(segment);
    const simple = name => /^[\w.@%+,=:-]+$/.test(name);
    if (command)
        for (const name of builtins) if (name.startsWith(base)) names.add(name);
    for (const path of dirs) {
        const candidates = lookup(kernel, path || '.', true).filter(n => n.startsWith(base));
        for (const name of candidates) {
            if (!simple(name) || name === '.' || name === '..' ||
                (name.startsWith('.') && !base.startsWith('.'))) continue;
            if ((command || cd) && candidates.length <= 24) {
                const mode = lookup(kernel, path + name, false);
                const type = mode & 0xf000;
                if (cd ? type !== 0x4000 : type !== 0x8000 || !(mode & 0o111)) continue;
            }
            names.add(name);
        }
    }
    const sorted = [...names].sort();
    if (!sorted.length) return {suffix:'', hint:'No matches'};
    const first = sorted[0], last = sorted.at(-1);
    if (sorted.length === 1) {
        const mode = !command && lookup(kernel, dir + first, false);
        return {suffix:first.slice(base.length) + ((mode & 0xf000) === 0x4000 ? '/' : ' '), hint:''};
    }
    let i = base.length;
    while (first[i] === last[i]) i++;
    const hint = sorted.slice(0, 60).join('  ') +
        (sorted.length > 60 ? '  … ' + (sorted.length - 60) + ' more' : '');
    return {suffix:first.slice(base.length, i), hint};
}
