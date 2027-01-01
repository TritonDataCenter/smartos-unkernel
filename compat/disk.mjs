// Ship the disk and JIT host modules from the same pinned checkout as kwemu.
// The browser needs JavaScript MIME types, including for relative imports.
import {stripTypeScriptTypes} from 'node:module';
import {mkdirSync, readFileSync, writeFileSync, copyFileSync} from 'node:fs';
import {dirname, join} from 'node:path';

const [, , root, out] = process.argv;
for (const mod of ['core/jit', 'web/opfs', 'core/opfs-disk', 'core/block', 'core/kwsparse',
    'core/zero-scan', 'core/simd']) {
    const source = readFileSync(join(root, 'js', mod + '.ts'), 'utf8');
    const dest = join(out, mod + '.mjs');
    mkdirSync(dirname(dest), {recursive:true});
    writeFileSync(dest, stripTypeScriptTypes(source).replaceAll('.ts"', '.mjs"'));
}
copyFileSync(join(root, 'LICENSE-MIT'), join(out, 'LICENSE-MIT.txt'));
