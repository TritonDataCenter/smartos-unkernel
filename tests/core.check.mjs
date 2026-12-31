import {readFileSync} from 'node:fs';
import assert from 'node:assert/strict';
import test from 'node:test';

test('kernel partial link includes startup caller, VM, VFS, UFS and ELF', () => {
    const symbols = readFileSync('build/core.symbols', 'utf8');
    const functions = new Set(symbols.split('\n')
        .filter(line => / T /.test(line))
        .map(line => line.split(/\s+/).at(-1)));
    for (const name of [
        'main', 'thread_create', 'exec_common', 'elfexec', 'elf_mod_init',
        'ufs_mod_init', 'vfs_init', 'resolvepath', 'lookuppn', 'pn_get',
        'as_map', 'segvn_create', 'smmap32', 'page_create', 'vmem_init', 'kmem_init'
    ]) assert.ok(functions.has(name), 'missing ' + name);
    for (const name of ['_init', '_fini', '_info']) assert.ok(!functions.has(name));
});
