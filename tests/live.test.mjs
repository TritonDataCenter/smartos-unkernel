import test from 'node:test';
import assert from 'node:assert/strict';
import {closeSync, openAsBlob, openSync, readSync, readFileSync} from 'node:fs';
import {openArchive} from '../archive.mjs';
import {complete} from '../boot/complete.mjs';
import {start} from '../boot/start.mjs';
import {guest} from '../exec.mjs';
import {processCall} from '../process.mjs';

const wasm = name => new WebAssembly.Module(readFileSync('build/' + name + '.wasm'));
const boot = wasm('boot'), cpu = wasm('cpu');
const pi = {skip: !process.env.PI};

async function archiveFile(path) {
    const read = await openArchive(await openAsBlob(process.env.PI));
    return read(path);
}

async function run(runtime, mib = 16, clock) {
    const fd = openSync(process.env.PI, 'r');
    try {
        const read = (offset, dst) => readSync(fd, dst, 0, dst.length, offset);
        return await start(boot, mib, read, {guest: runtime, clock});
    } finally {
        closeSync(fd);
    }
}

test('resolvepath uses UFS inodes, follows links and respects guest buffers', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        function resolve(path, size = 1024) {
            page.fill(0);
            page.set(new TextEncoder().encode(path));
            page.fill(255, 2048);
            const n = sys.resolve(4096, 6144, size);
            if (n < 0) return n;
            assert.equal(page[2048 + n], 255);
            return new TextDecoder().decode(page.subarray(2048, 2048 + n));
        }
        assert.equal(resolve('///lib/./../sbin/init'), '/sbin/init');
        assert.equal(resolve('/sbin/sh'), '/usr/bin/i86/ksh93');
        assert.equal(resolve('/bin/ls'), '/usr/bin/ls');
        assert.equal(resolve('/missing'), -2);
        assert.equal(resolve('/lib/ld.so.1/'), -20);
        assert.equal(resolve('/sbin/init', 3), '/sb');
        assert.equal(sys.resolve(4096, 8192, 10), -14);
        assert.equal(sys.resolve(8192, 6144, 10), -14);
        assert.equal(sys.resolve(8192, 8192, 0), 0);
        assert.equal(resolve('/' + 'a'.repeat(1023)), -78);
    }});
});

test('faccessat shares access checks for absolute and working-directory paths', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const cwd = 0xffd19553;
        function check(path, mode, flags = 4, fd = cwd) {
            page.set(new TextEncoder().encode(path + '\0'));
            return sys.fileCall(45, fd, 4096, mode, flags);
        }
        assert.equal(check('/sbin/init', 1), 0);
        assert.equal(check('sbin/init', 1, 0), 0);
        assert.equal(check('/sbin/init', 1, 4, -1), 0);
        assert.equal(check('/sbin/init', 2), -30);
        assert.equal(check('/etc/release', 1), -13);
        assert.equal(check('/missing', 0), -2);
        assert.equal(check('/sbin/init', 16), -22);
        assert.equal(check('/sbin/init', 0, 1), -22);
        assert.equal(check('sbin/init', 1, 4, -1), -9);
        assert.equal(check('sbin/init', 1, 4, 0), -20);
        assert.equal(check('/sbin', 8, 0), 0); // legacy E_OK is ignored
        const dir = sys.fileCall(5, 4096, 0);
        assert.ok(dir >= 3);
        assert.equal(check('init', 1, 4, dir), 0);
        assert.equal(sys.fileCall(6, dir), 0);
        assert.equal(sys.fileCall(45, cwd, 0, 1, 4), -14);
        assert.equal(sys.fileCall(45, cwd, 8192, 1, 4), -14);
    }});
});

test('directory-relative calls use the descriptor, reject stale directories and respect read-only UFS', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Int32Array(page.buffer, page.byteOffset, 1024);
    const path = name => page.set(new TextEncoder().encode(name + '\0'));
    await run({vm, enter({fileCall: f}) {
        path('/sbin');
        const sbin = f(5, 4096, 0);
        assert.ok(sbin >= 3);
        path('sh');
        assert.equal(f(67, sbin, 4096, 4608, 0x1000), 0);
        assert.equal(words[128 + 6] & 0o170000, 0o120000);
        assert.equal(f(67, sbin, 4096, 4608, 2), 0);
        assert.equal(words[128 + 6] & 0o170000, 0o100000);
        assert.equal(f(67, sbin, 4096, 4608, 1), -22);
        assert.equal(f(101, sbin, 4096, 0o644, 0), -30);
        assert.equal(f(68, sbin, 4096, 1, 0), -30);
        const executable = f(69, sbin, 4096, 0, 0);
        assert.ok(executable > sbin);
        assert.equal(f(68, executable, 4096, 0, 0), -20);
        assert.equal(f(68, -1, 4096, 0, 0), -9);
        path('/tmp/work');
        assert.equal(f(80, 4096, 0o755), 0);
        const dir = f(68, -1, 4096, 0, 0);
        assert.ok(dir > executable);
        path('hello');
        const fd = f(68, dir, 4096, 0x101, 0o644);
        assert.ok(fd > dir);
        assert.equal(f(6, fd), 0);
        assert.equal(f(101, dir, 4096, 0o600, 0), 0);
        assert.equal(f(56, dir, 4096, 42, 43, 0x1000), 0);
        assert.equal(f(56, dir, 4096, 1, 2, 1), -22);
        words.set([100, 1, 200, 2], 64);
        assert.equal(f(110, 1, dir, 4096, 4352, 0), 0);
        assert.equal(f(67, dir, 4096, 4608, 0), 0);
        assert.equal(words[128 + 6] & 0o777, 0o600);
        assert.deepEqual([...words.slice(136, 138)], [42, 43]);
        assert.deepEqual([...words.slice(143, 147)], [100, 1, 200, 2]);
        assert.equal(f(65, dir, 4096, 0), 0);
        assert.equal(f(67, dir, 4096, 4608, 0), -2);
        path('/tmp/work');
        assert.equal(f(79, 4096), 0);
        assert.equal(f(80, 4096, 0o755), 0);
        path('hello');
        assert.equal(f(68, dir, 4096, 0x101, 0o644), -2);
        assert.equal(f(6, dir), 0);
    }});
});

test('stock tar and pax round-trip regular files in the guest', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'cd /tmp && print hi > note && cp /usr/bin/cmp bin && ' +
        'tar cf a.tar note bin && rm note bin && tar xf a.tar && ' +
        'cmp /usr/bin/cmp bin && cat note && pax -wf b.tar note && ' +
        'rm note && pax -rf b.tar && cat note']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.deepEqual(result.failures, []);
    assert.equal(result.exitCode, 0, result.output);
    assert.equal(result.output, 'hi\nhi\n');
});

test('stock which resolves an executable through faccessat and skips missing names', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'which ls; print found=$?; which no-such-command; print missing=$?']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /\/usr\/bin\/ls\nfound=0\n/);
    assert.match(result.output, /missing=1\n/);
});

test('PI stat64, read-only opens and mmapobj result records', pi, async () => {
    const libc = await archiveFile('/lib/libc.so.1');
    const runtime = guest(cpu);
    const {vm} = runtime;
    const buf = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(buf.buffer, buf.byteOffset, buf.byteLength);
    buf.set(new TextEncoder().encode('/lib/libc.so.1\0'));
    runtime.enter = sys => {
        assert.equal(sys.config(6), 4096);
        assert.equal(sys.config(7), 100);
        assert.equal(sys.fileCall(215, 4096, 4352, 0), 0);
        assert.equal(data.getBigUint64(256 + 52, true), BigInt(libc.length));
        assert.equal(sys.fileCall(5, 4096, 1, 0), -30);
        const fd = sys.fileCall(5, 4096, 0, 0);
        assert.equal(fd, 3);
        const map = () => sys.mapObject(fd, 0x20000, 5120, 4608, 0);
        assert.equal(map(), -7);
        assert.equal(data.getUint32(512, true), 2);
        assert.equal(map(), 0);
        const addr = data.getUint32(1024, true);
        assert.equal(data.getUint32(1024 + 16, true), 5);
        assert.equal(data.getUint32(1024 + 20, true), 2);
        assert.equal(vm.load8(addr), 127);
        assert.equal(vm.store(addr, 0), -1);
        assert.equal(sys.fileCall(6, fd, 0, 0), 0);
        assert.equal(map(), -9);
    };
    await run(runtime);
});

test('Bash sources complete SmartOS libraries longer than 8 KiB', pi, async () => {
    const script = '. /lib/sdc/config.sh && . /lib/sdc/usb-key.sh && ' +
        'declare -F load_sdc_config usb_key_version';
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c', "/bin/bash -c '" + script + "'"]);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.output, 'load_sdc_config\nusb_key_version\n');
    assert.equal(result.exitCode, 0);
});

test('initial user stack limit and stack registration share the guest address space', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.stackLimit(4096, 65536), 0);
        assert.equal(data.getUint32(0, true), 65536);
        assert.equal(data.getUint32(4, true), 65536);
        const context = (cmd, addr) => sys.context32(cmd, addr, 0xdfff0000, 0xe0000000);
        assert.equal(context(0, 4096), 0);
        assert.equal(data.getUint32(24, true), 0xdfff0000);
        assert.equal(data.getUint32(28, true), 65536);
        assert.equal(context(3, 8191), -14);
        assert.equal(context(3, 4120), 0);
        assert.equal(context(2, 4096), 0);
        assert.equal(data.getUint32(0, true), 4120);
    }});
});

test('native libc gets LP64 stack bounds, registration and rlimits', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        function call(number, op, addr) {
            let result;
            const probe = {ax: () => BigInt(number), bits: () => 64, result32: r => result = r};
            assert.ok(processCall(probe, sys, [op, addr], 0xe0000000, 65536));
            return result;
        }
        assert.equal(call(100, 0, 4096), 0);
        assert.equal(data.getBigUint64(32, true), 0xdfff0000n);
        assert.equal(data.getBigUint64(40, true), 65536n);
        assert.equal(call(100, 3, 8192 - 12), -14);
        assert.equal(call(100, 3, 4128), 0);
        data.setBigUint64(0, -1n, true);
        assert.equal(call(100, 2, 4096), 0);
        assert.equal(data.getBigUint64(0, true), 4128n);
        assert.equal(call(129, 3, 4096), 0);
        assert.equal(data.getBigUint64(0, true), 65536n);
        assert.equal(data.getBigUint64(8, true), 65536n);
    }});
});

test('alternate signal stack is inherited on fork and disabled on exec', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    await run({vm, enter(sys) {
        function alt(set, old) {
            let result;
            const probe = {ax: () => 97n, result32: r => result = r};
            assert.ok(processCall(probe, sys, [set, old]));
            return result;
        }
        assert.equal(alt(0, 4096), 0);
        assert.equal(page[2], 2); // SS_DISABLE
        page.set([4096, 128, 0]);
        assert.equal(alt(4096, 0), -12);
        page[1] = 4096;
        assert.equal(alt(4096, 0), 0);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(alt(0, 4128), 0);
        assert.deepEqual([...page.slice(8, 11)], [4096, 4096, 0]);
        sys.commitExec(64);
        assert.equal(alt(0, 4128), 0);
        assert.equal(page[12], 2);
        assert.equal(alt(8192, 0), -14);
        page.set([4096, 0, 4096, 0, 0, 0]);
        assert.equal(alt(4096, 4096), 0);
        assert.equal(page[4], 2);
        assert.equal(alt(0, 4096), 0);
        assert.deepEqual([...page.slice(0, 5)], [4096, 0, 4096, 0, 0]);
        sys.finishChild(0);
        assert.equal(alt(0, 4096), 0);
        assert.deepEqual([...page.slice(0, 3)], [4096, 4096, 0]);
    }});
});

test('stock init launches configd and checkpoints the archive repository byte for byte', pi, async () => {
    const calls = [], times = [], lwps = [], ports = [], unmaps = [];
    const channelFds = new Set();
    const runtime = guest(cpu, (_, call, args) => {
        if (call === 54 && args[1] === 0x53455604) channelFds.add(args[0]); // SEV_SUBSCRIBE
        if (call === 117) unmaps.push(args[0]);
        if (call === 182) ports.push(args[0]);
        if (call === 159 || call === 162) lwps.push([call, ...args.slice(0, 2)]);
        if (call === 13) times.push(args[3]);
        if (call === 227) calls.push(args.slice(0, 3));
    });
    const expected = await archiveFile('/etc/svc/repository.db');
    const commands = [
        'cat /etc/svc/volatile/system-filesystem-root:default.log',
        'svcs -H -o state svc:/system/filesystem/root:default',
        'svcprop -p restarter/state system/filesystem/root:default',
        'svcs -H -o state,fmri svc:/network/datalink-management:default',
        'svcs -H -o state,fmri svc:/network/ip-interface-management:default',
        'ipadm show-addr',
        'svcs -H -o state,fmri svc:/network/early-admin:default',
        'svcs -H -o state,fmri svc:/system/kbmd:default',
        'svcs -H -o state,fmri svc:/system/filesystem/minimal:default',
        'svcs -H -o state,fmri svc:/system/manifest-import:default',
        'svcs -H -o state,fmri svc:/system/sysevent:default',
        'svcs -H -o state,fmri svc:/milestone/single-user:default',
        'svcs -H -o state,fmri svc:/system/cron:default',
        'svcs -H -o state,fmri svc:/system/hotplug:default',
        'cat /var/cron/log',
        'svcs -H -o state,fmri svc:/system/smartdc/vminfod:default',
        'tail -80 /etc/svc/volatile/system-smartdc-vminfod:default.log',
        '/usr/vm/sbin/vminfo ping',
        'vmadm list',
        '/usr/vm/sbin/vminfo ping',
        'sysinfo -u',
        'tail -12 /etc/svc/volatile/system-smartdc-vminfod:default.log',
        '/usr/vm/sbin/vminfo status',
        'svcs -H -o state,fmri svc:/system/smartdc/metadata:default',
        'who -b',
        'svccfg -s system/filesystem/root:default setprop general/guestcheck = astring: foreground',
        'svcprop -c -p general/guestcheck system/filesystem/root:default',
        'svccfg -s system/filesystem/root:default delprop general/guestcheck',
        'svcs -xv',
        'exit 0'
    ];
    runtime.diagnostics = boot => {
        assert.ok(boot.attachments.some(e => e.path === '/etc/svc/volatile/dladm/dlmgmt_door'));
        return () => commands.shift() ?? null;
    };
    const enter = runtime.enter;
    runtime.enter = async (sys, files, events) => {
        const result = await enter(sys, files, events);
        const {vm} = runtime;
        const ptr = Number(vm.map(4096n, 6));
        assert.ok(ptr);
        const page = new Uint8Array(vm.memory.buffer, ptr, 4096);
        page.set(new TextEncoder().encode('/etc/svc/repository-boot\0'));
        const fd = sys.fileCall(5, 4096, 0);
        assert.ok(fd >= 0, 'checkpoint became the boot backup');
        for (let off = 0; off < expected.length; off += page.length) {
            const chunk = expected.subarray(off, off + page.length);
            assert.equal(sys.fileCall(3, fd, 4096, page.length), chunk.length);
            assert.deepEqual(page.subarray(0, chunk.length), chunk);
        }
        assert.equal(sys.fileCall(3, fd, 4096, 1), 0);
        sys.fileCall(6, fd);
        return result;
    };
    const {result, events} = await run(runtime, 128);
    assert.deepEqual(result.paths.slice(0, 2), [
        {path: '/lib/ld.so.1', result: 12}, {path: '/sbin/init', result: 10}
    ]);
    assert.ok(result.objects.includes('/lib/libc.so.1'));
    assert.ok(result.instructions > 23640);
    assert.deepEqual(events.at(-1), [9, 6, 0]);
    assert.ok(result.opens.some(o => o.path === '/system/contract/process/template'));
    assert.deepEqual(result.execs.slice(0, 2), [
        {pid: 2, name: '/sbin/sh', argv: ['INITSH', '-c', 'exec /sbin/autopush -f /etc/iu.ap']},
        {pid: 2, name: '/sbin/autopush', argv: ['/sbin/autopush', '-f', '/etc/iu.ap']}
    ]);
    assert.deepEqual(result.execs[3], {
        pid: 3, name: '/sbin/soconfig', argv: ['/sbin/soconfig', '-d', '/etc/sock2path.d']
    });
    assert.ok(result.execs.some(e => e.pid === 4 && e.name === '/lib/svc/bin/svc.startd'));
    assert.ok(result.opens.some(o => o.path === '/dev/null' && o.result === 0));
    assert.doesNotMatch(result.output, /Can't daemonize/);
    assert.equal(lwps[0][0], 159);
    assert.equal(lwps[0][2], 0x80);
    assert.deepEqual(lwps[1].slice(0, 2), [162, 2]);
    assert.ok(result.opens.some(o => o.path === '/etc/svc/repository.db' && o.result >= 0));
    assert.ok(result.opens.some(o => o.path === '/etc/svc/volatile/svc_nonpersist.db' && o.result >= 0));
    assert.ok(!result.opens.some(o => o.path === '/etc/svc/volatile/db_errors'));
    assert.deepEqual(result.attachments[0], {pid: 7, path: '/etc/svc/volatile/repository_door'});
    assert.doesNotMatch(result.output, /Backend copy failed|unable to create checkpoint/);
    assert.ok(result.opens.some(o => o.path === '/etc/svc/volatile/repository_door' && o.result >= 0));
    assert.ok(result.servers.includes(7));
    assert.ok(result.opens.some(o => o.path === '/etc/svc/volatile/startd.ready' && o.result >= 0));
    assert.doesNotMatch(result.output, /Fatal error:|Could not create thread/);
    assert.ok(result.deferred >= 1);
    assert.ok(result.doorCalls > 40000, 'restarter uses the repository session door');
    assert.ok(unmaps.some(base => base >= 0x60000000), 'linker unloads object pages');
    assert.ok(result.opens.some(o => o.path?.endsWith('/system-filesystem-root:default.log') && o.result >= 0));
    assert.ok(result.execs.some(e => e.name === '/sbin/sh' &&
        e.argv.at(-1) === 'exec /lib/svc/method/fs-root'));
    assert.ok(result.opens.some(o => o.path === '/lib/svc/share/fs_include.sh' && o.result >= 0));
    assert.ok(result.execs.some(e => e.name === '/usr/sbin/lofiadm' && e.argv.includes('/usr.lgz')));
    assert.ok(result.execs.some(e => e.name === '/usr/sbin/devfsadm'));
    assert.ok(result.children.some(child => child.pid === 8 && child.code === 0));
    assert.ok(result.execs.some(e => e.name === '/sbin/dlmgmtd'));
    assert.equal(result.shell.exitCode, 0);
    assert.ok(result.shell.doorCalls > 0);
    assert.ok(result.attachments.some(e => e.path === '/etc/svc/volatile/ipadm/ipmgmt_door'));
    assert.match(result.shell.output, /\nonline\s+svc:\/network\/ip-interface-management:default/);
    assert.ok(result.execs.some(e => e.name.endsWith('/svcadm') && e.argv.includes('varpd')));
    assert.match(result.shell.output, /\nonline\s+svc:\/network\/early-admin:default/);
    const kbmd = result.attachments.find(e => e.path === '/etc/svc/volatile/kbmd/kbmd_door');
    assert.ok(kbmd && result.servers.includes(kbmd.pid));
    assert.match(result.shell.output, /\nonline\s+svc:\/system\/kbmd:default/);
    assert.match(result.shell.output, /\nonline\s+svc:\/system\/filesystem\/minimal:default/);
    assert.match(result.shell.output, /\nonline\s+svc:\/system\/manifest-import:default/);
    const eventDoor = result.attachments.find(e => e.path === '/var/run/sysevent_door');
    assert.ok(eventDoor && result.servers.includes(eventDoor.pid));
    assert.match(result.shell.output, /\nonline\s+svc:\/system\/sysevent:default/);
    assert.match(result.shell.output, /\nonline\s+svc:\/milestone\/single-user:default/);
    assert.match(result.shell.output, /\nonline\s+svc:\/system\/cron:default/);
    const cron = result.shell.output.match(/cron started \*\*\*\s+pid = (\d+)/);
    assert.ok(cron && result.waiters.includes(Number(cron[1])));
    assert.ok(result.execs.some(e => e.name === '/usr/vm/sbin/vminfod'));
    const mail = result.execs.filter(e => e.name === '/usr/lib/smtp/sendmail/sendmail');
    assert.ok(mail.some(e => e.argv.includes('-bi')), 'SMTP method tried to rebuild aliases');
    assert.ok(mail.some(e => e.argv.includes('-Ac')), 'sendmail-client launched its queue runner');
    const agent = result.execs.find(e => e.name === '/usr/vm/sbin/metadata');
    assert.ok(agent && result.waiters.includes(agent.pid));
    assert.match(result.shell.output, /\nonline\s+svc:\/system\/smartdc\/metadata:default/);
    assert.match(result.shell.output, /eventsListeners: \(1 listeners?\)\s+- Metadata Agent .*\/usr\/vm\/sbin\/metadata/);
    assert.match(result.shell.output, /who -b\n[^\n]*system boot/);
    assert.ok(result.execs.some(e => e.name === '/usr/lib/saf/ttymon' && e.pid === result.pid));
    assert.equal(result.eax, 183); // pollsys on the console
    assert.match(result.output, /wscons login: \s*$/);
    assert.doesNotMatch(result.output, /ttymon:|flush_input failed|drain of ouput failed/);
    const watchers = result.execs.filter(e => e.name === '/usr/vm/sbin/fswatcher');
    assert.equal(watchers.length, 1);
    assert.ok(result.opens.some(o => o.path === '/dev/sysevent' && channelFds.has(o.result)));
    const feeds = result.execs.filter(e => e.name === '/usr/sbin/sysevent');
    for (const feed of ['com.sun:zones:status', 'EC_zone', 'ESC_ZFS_history_event'])
        assert.ok(feeds.some(e => e.argv.includes(feed)), feed);
    const statusFeed = feeds.find(e => e.argv.includes('com.sun:zones:status'));
    assert.ok(result.servers.includes(statusFeed.pid), 'zone callback server parked');
    const configFeed = feeds.find(e => e.argv.includes('EC_zone'));
    assert.ok(result.servers.includes(configFeed.pid), 'configuration watcher parked');
    const historyFeed = feeds.find(e => e.argv.includes('ESC_ZFS_history_event'));
    assert.ok(result.servers.includes(historyFeed.pid), 'ZFS history watcher parked');
    assert.match(result.shell.output, /global watchers ready/);
    assert.match(result.shell.output, /starting vm watchers/);
    const service = result.execs.find(e => e.name === '/usr/vm/sbin/vminfod');
    assert.ok(result.waiters.includes(service.pid), 'listener remains alive after method exit');
    assert.match(result.shell.output, /boot sequence complete/);
    assert.match(result.shell.output, /handle sysinfo fs change .*FILE_RENAME_TO.*finished task/);
    assert.match(result.shell.output, /state: running \(working\)/);
    assert.match(result.shell.output, /\/usr\/vm\/sbin\/vminfo ping\npong\nsmartos# vmadm list\nUUID\s+TYPE\s+RAM\s+STATE\s+ALIAS\s*\nsmartos# \/usr\/vm\/sbin\/vminfo ping\npong\n/);
    assert.doesNotMatch(result.shell.output, /ctrun: wait failed|connect ECONNREFUSED/);
    const hotplug = result.attachments.find(e => e.path === '/var/run/hotplugd_door');
    assert.ok(hotplug && result.servers.includes(hotplug.pid));
    assert.match(result.shell.output, /\nonline\s+svc:\/system\/hotplug:default/);
    assert.match(result.shell.output, /127\.0\.0\.1\/8/);
    assert.match(result.shell.output, /::1\/128/);
    const explain = result.shell.execs.find(e => e.name === '/usr/bin/svcs' && e.argv.includes('-xv'));
    assert.ok(explain && result.shell.children.some(c => c.pid === explain.pid && c.code === 0));
    assert.match(result.shell.output, /\nforeground\n/);
    assert.doesNotMatch(result.shell.output, /svccfg:|svcprop:|command stopped/);
    assert.ok(result.opens.some(o => o.path === '/etc/svc/repository.db-journal' && o.result >= 0));
    assert.match(result.shell.output, /Method "start" exited with status 0/);
    assert.equal(result.shell.output.split('\n').filter(line => line === 'online').length, 2);
    assert.match(result.shell.output, /\nonline\s+svc:\/network\/datalink-management:default/);
    assert.equal(ports[0], 0x100);
    assert.ok(result.children.some(child => child.pid === 6 && child.code === 0));
    assert.ok(!result.children.some(child => child.pid === 7));
    assert.ok(result.opens.some(o => o.path === '/system/contract/process/4/ctl' && o.result >= 0));
    assert.doesNotMatch(result.output, /process bundle open failed|Couldn't open process pbundle/);
    assert.equal(result.limit, undefined);
    assert.equal(result.socketRequests, 22);
    assert.ok(result.opens.some(o => o.path === '/etc/svc/volatile/init-next.state' && o.result >= 0));
    assert.ok(result.opens.some(o => o.path === '/etc/inittab' && o.result >= 0));
    assert.doesNotMatch(result.output, /Couldn't create process template|Could not duplicate/);
    assert.ok(result.execs.some(e => e.pid === 6 && e.name === '/lib/svc/bin/svc.configd'));
    assert.equal(times[0], 0x80596ff); // main after time@plt
    assert.ok(calls.some(([op, id, attr]) => op === 2 && id === 0 && attr === 7));
    assert.ok(result.opens.some(o => o.path === '/etc/svc/volatile/init.state' && o.result >= 3));
});

test('the worker exposes one process with its own mask and global zone', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.identity(20), 1n);
        assert.equal(sys.identity(164), 1n);
        assert.equal(sys.identity(24), 0n);
        assert.equal(sys.identity(47), 0n);
        assert.equal(sys.processInfo(60, 0o7777), 0o22);
        assert.equal(sys.processInfo(60, 0o22), 0o777);
        assert.equal(sys.processInfo(227, 2, 0, 7, 4096, 4), 4);
        assert.equal(page[0], 1);
        assert.equal(sys.processInfo(227, 2, 0, 7, 8192, 4), -14);
        assert.equal(sys.broadcast(8192), -14);
        page[3] = 1;
        assert.equal(sys.broadcast(4096), 0);
        assert.equal(page[3], 0);
        assert.equal(vm.fpstart(4096, 0x137f, 0x1f80), 1);
        assert.equal(page[0], 3);
        assert.equal(vm.fpstart(8192, 0, 0), -14);
    }});
});

test('temporary cache directories list files and reject unsafe removal', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const path = name => bytes.set(new TextEncoder().encode(name + '\0'));
    await run({vm, enter({fileCall: file}) {
        path('/tmp/cache');
        assert.equal(file(80, 4096, 0o700), 0);
        path('/tmp/cache/info');
        const fd = file(5, 4096, 0x502, 0o600);
        assert.equal(fd, 3);
        assert.equal(file(6, fd), 0);
        path('/tmp/cache');
        assert.equal(file(65, -1, 4096, 1), -93);
        assert.equal(file(65, -1, 4096, 2), -22);
        path('/tmp/cache/info');
        assert.equal(file(65, -1, 4096, 0), 0);
        path('/tmp/cache');
        assert.equal(file(65, -1, 4096, 1), 0);
        assert.equal(file(79, 4096), -2);
        path('/tmp/../etc/check');
        assert.equal(file(5, 4096, 0x502, 0o600), -30);
        path('/dev/fd/256');
        assert.equal(file(5, 4096, 0), -9);
    }});
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c',
        'echo ok >/tmp/one; ls /tmp; /bin/bash -c "cat <(echo pipe)"']);
    shell.mountUsr = true;
    const {result} = await run(shell, 128);
    assert.equal(result.output, 'one\npipe\n');
    assert.equal(result.exitCode, 0);
});

test('libc temporary files and one staging directory under /var/tmp', pi, async () => {
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c',
        'mkdir /var/tmp/.imgadm-downloads && echo image >/var/tmp/.imgadm-downloads/test && ' +
        'echo other >/tmp/test && echo staging >/var/tmp/test && ' +
        'ls /var/tmp/ && cat /var/tmp/test /tmp/test /var/tmp/.imgadm-downloads/test && ' +
        'rm /var/tmp/.imgadm-downloads/test && rmdir /var/tmp/.imgadm-downloads']);
    shell.mountUsr = true;
    const {result} = await run(shell, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.equal(result.output, 'test\nstaging\nother\nimage\n');
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter({fileCall: file}) {
        page.set(new TextEncoder().encode('/var/tmp/test\0'));
        assert.equal(file(5, 4096, 0), -2); // volatile after restart
        page.set(new TextEncoder().encode('/var/tmp/../outside\0'));
        assert.equal(file(5, 4096, 0x502, 0o600), -30);
    }});
});

test('volatile handles survive replacement, respect limits and stay off UFS', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const put = (offset, path) => bytes.set(new TextEncoder().encode(path + '\0'), offset);
    put(0, '/etc/svc/volatile/init.state');
    put(128, '/etc/svc/volatile/init-next.state');
    put(256, '/etc/svc/volatile/../escape');
    put(384, '/sbin/init');
    put(640, '/etc/svc/volatile//init.state');
    put(768, '/etc/svc/volatile///init-next.state');
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        const log = file(225, 4736, 0x109, 0o644);
        assert.equal(log, 3);
        assert.equal(file(6, log), 0);
        assert.equal(file(134, 4096, 4864), 0);
        assert.equal(file(10, 4224), 0);
        const old = file(5, 4096, 0x502, 0o600);
        assert.equal(old, 3);
        assert.equal(file(5, 4096, 0x502, 0o600), -17);
        assert.equal(file(5, 4352, 0x502, 0o600), -30);
        const next = file(5, 4224, 0x301, 0o600);
        assert.equal(file(4, next, 4480, 10), 10);
        assert.equal(file(3, next, 4608, 10), -9);
        assert.equal(file(6, next), 0);
        assert.equal(file(134, 4224, 4096), 0);
        assert.equal(file(3, old, 4608, 10), 0);
        assert.equal(file(5, 4224, 0), -2);
        const fd = file(5, 4096, 2);
        assert.equal(file(10, 4096), 0);
        assert.equal(file(5, 4096, 0), -2);
        assert.equal(file(3, fd, 4608, 20), 10);
        assert.equal(new TextDecoder().decode(bytes.slice(512, 522)), '/sbin/init');
        assert.equal(sys.seek(fd, 65535n, 0), 65535);
        assert.equal(file(4, fd, 4480, 10), 10);
        assert.equal(sys.seek(fd, 65534n, 0), 65534);
        assert.equal(file(3, fd, 4608, 11), 11);
        assert.equal(bytes[512], 0);
        assert.equal(new TextDecoder().decode(bytes.slice(513, 523)), '/sbin/init');
        assert.equal(sys.seek(fd, 8388608n, 0), 8388608);
        assert.equal(file(4, fd, 4480, 1), -27);
        const elf = file(5, 4480, 0);
        assert.equal(file(3, elf, 4608, 4), 4);
        assert.deepEqual([...bytes.slice(512, 516)], [127, 69, 76, 70]);
        assert.equal(sys.seek(elf, -3n, 1), 1);
        assert.equal(file(3, elf, 4608, 1), 1);
        assert.equal(bytes[512], 69);
        assert.equal(sys.seek(elf, -3n, 1), -22);
    }});
});

test('brk grows from the ELF tail, without replacing its final page', pi, async () => {
    const runtime = guest(cpu);
    const {vm} = runtime;
    vm.map(4096n, 6);
    vm.store(4500, 42);
    runtime.enter = sys => {
        assert.equal(sys.brk32(4512, 0), 4512);
        assert.equal(sys.brk32(4512, 9000), 0);
        assert.equal(sys.brk32(4512, 0), 9000);
        assert.equal(vm.load8(4500), 42);
        assert.equal(vm.load8(8192), 0);
        assert.equal(sys.brk32(4512, 4096), -12);
        assert.equal(sys.brk32(4512, 4512 + 5 * 1024 * 1024), 0);
        assert.equal(sys.brk32(4512, 4512 + 18 * 1024 * 1024), 0);
        assert.equal(sys.brk32(4512, 4513 + 32 * 1024 * 1024), -12);
        assert.equal(sys.brk32(4512, 0x40000001), -12);
    };
    await run(runtime);
});

test('illumos signal actions and masks round-trip through i386 guest buffers', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.config(24), 74);
        assert.equal(sys.signalCall(99, 2, 4096, 0), 0);
        assert.equal(data.getUint32(0, true), 0xffffffff);
        assert.equal(sys.signalCall(95, 3, 4096, 0), 0);
        assert.equal(sys.signalCall(95, 0, 0, 4096), 0);
        const mask = (0xffffffff & ~(1 << 8) & ~(1 << 22)) >>> 0;
        assert.equal(data.getUint32(0, true), mask);
        assert.equal(sys.context32(0, 4608, 0xdfff0000, 0xe0000000), 0);
        assert.equal(data.getUint32(520, true), mask);
        assert.equal(sys.lwpMask(3, 0, 0, 0, 0) & 0xffffffffn, BigInt(mask));
        data.setUint32(68, 0x1234, true);
        assert.equal(sys.signalCall(98, 9, 4160, 0), -22);
        assert.equal(sys.signalCall(98, 2, 8192, 0), -14);
        assert.equal(sys.signalCall(98, 2, 4160, 0), 0);
        assert.equal(sys.signalCall(98, 2, 0, 4224), 0);
        assert.equal(data.getUint32(132, true), 0x1234);
        assert.equal(data.getUint32(152, true), 0);
    }});
});

test('ttymon validates and stacks terminal modules on the workstation console', pi, async () => {
    for (const bits of [32, 64]) {
        const {vm} = guest(cpu);
        const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
        const data = new DataView(page.buffer, page.byteOffset, page.length);
        const put = (offset, value) => page.set(new TextEncoder().encode(value + '\0'), offset);
        put(0, '/dev/sad/user');
        put(32, '/dev/wscons');
        put(128, 'ldterm');
        put(137, 'ttcompat');
        put(146, 'unknown');
        await run({vm, enter(sys) {
            sys.commitExec(bits);
            const file = sys.fileCall;
            const sad = file(5, 4096, 2);
            const tty = file(5, 4128, 2);
            assert.ok(sad >= 3 && tty > sad);
            const validate = count => {
                data.setInt32(64, count, true);
                return file(54, sad, 0x4403, 4160);
            };
            assert.equal(validate(0), -22);
            assert.equal(validate(17), -22);
            assert.equal(validate(2), -14);
            data.setUint32(64 + bits / 8, 4224, true);
            assert.equal(validate(2), 0);
            assert.equal(validate(3), 1);
            assert.equal(file(3, sad, 4352, 1), -6);
            assert.equal(file(4, sad, 4352, 1), -6);
            const ioctl = (op, addr = 0, fd = tty) => file(54, fd, op, addr);
            assert.equal(sys.feed(8), 0);
            assert.equal(ioctl(0x5305, 0), -22);
            assert.equal(ioctl(0x5305, 1), 0);
            assert.equal(file(3, tty, 4352, 1), -11);
            assert.equal(ioctl(0x5405, 1), 0);
            assert.equal(ioctl(0x5405, 0), -48);
            assert.equal(ioctl(0x5303), -22);
            assert.equal(ioctl(0x5302, 4242), -22);
            assert.equal(ioctl(0x5302, 4224), 0);
            assert.equal(ioctl(0x5302, 4233), 0);
            assert.equal(ioctl(0x5304, 4352, 1), 0);
            assert.deepEqual(page.slice(256, 265), page.slice(137, 146));
            assert.equal(ioctl(0x530b, 4224), 1);
            assert.equal(ioctl(0x5303), 0);
            assert.equal(ioctl(0x530b, 4233), 0);
            assert.equal(ioctl(0x5303), 0);
            assert.equal(ioctl(0x5304, 4352), -22);
        }});
    }
});

test('console descriptors share settings and capture guest bytes', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    page.set(new TextEncoder().encode('/dev/syscon\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        const fd = file(5, 4096, 0x802);
        assert.equal(fd, 3);
        assert.equal(file(62, fd, 3), 2);
        assert.equal(file(54, fd, 0x540d, 4352), 0);
        page[256] = 123;
        assert.equal(file(54, fd, 0x540e, 4352), 0);
        assert.equal(file(54, 1, 0x540d, 4608), 0);
        assert.equal(page[512], 123);
        assert.equal(file(4, fd, 8192, 10), -14);
        assert.equal(file(4, fd, 4096, 4), 4);
        assert.equal(file(4, 2, 4100, 7), 7);
        const bytes = new Uint8Array(sys.memory.buffer, Number(sys.consoleBytes()), sys.consoleSize());
        assert.equal(new TextDecoder().decode(bytes), '/dev/syscon');
        assert.equal(file(6, fd), 0);
        assert.equal(file(4, fd, 4096, 4), -9);
        assert.equal(file(4, 1, 4096, 65536), -28);
    }});
});

test('stock ksh93 runs a script with variables, arithmetic and a chosen exit status', pi, async () => {
    const {result} = await run(guest(cpu, undefined, ['/sbin/sh', '-c',
        'x=6; print $((x * 7)); print $KSH_VERSION; pwd; exit 17']));
    assert.equal(result.exitCode, 17);
    assert.match(result.output, /^42\nVersion .*93.*\n\/\n$/);
    assert.ok(result.objects.includes('/usr/lib/libshell.so.1'));
});

test('stock maintenance program opens sysmsg and waits for console input', pi, async () => {
    const {result} = await run(guest(cpu, undefined, ['/sbin/sulogin']));
    assert.ok(result.opens.some(o => o.path === '/dev/sysmsg' && o.result >= 0));
    assert.match(result.output, /Enter user name for system maintenance/);
    assert.equal(result.eax, 3);
    assert.equal(result.exitCode, undefined);
});

test('stock ksh93 spawns zonename through command substitution', pi, async () => {
    const {result} = await run(guest(cpu, undefined, ['/sbin/sh', '-c',
        'print $(/sbin/zonename)']));
    assert.equal(result.exitCode, 0);
    assert.equal(result.output, 'global\n');
    assert.deepEqual(result.execs, [{pid: 2, name: '/sbin/zonename', argv: ['/sbin/zonename']}]);
    assert.deepEqual(result.children, [{pid: 2, code: 0}]);
});

test('uname reports the port identity and cat returns the actual PI release file', pi, async () => {
    const program = async (...args) => {
        const {result} = await run(guest(cpu, undefined, args));
        assert.equal(result.exitCode, 0);
        return result.output;
    };
    assert.equal(await program('/sbin/uname', '-a'), 'SunOS unkernel 5.11 wasm64 i86pc i386 i86pc\n');
    assert.equal(await program('/usr/bin/cat', '/etc/release'),
        new TextDecoder().decode(await archiveFile('/etc/release')));
});

test('shell resumes on input with variables intact and exits through the worker', pi, async () => {
    const lines = ['x=21', 'uname -a', 'ls /etc/sock2path.d', 'print $((x*2))', 'exit 7'];
    const prompts = [];
    const shell = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], async text => {
        prompts.push(text);
        await new Promise(resolve => setImmediate(resolve));
        return lines.shift();
    });
    const {result, events} = await run(shell);
    assert.equal(prompts.length, 5);
    assert.deepEqual(result.children, [{pid: 2, code: 0}, {pid: 3, code: 0}]);
    assert.match(prompts[2], /SunOS unkernel/);
    assert.match(prompts[3], /system%2Fkernel/);
    assert.match(prompts[4], /\n42\nsmartos# $/);
    assert.equal(result.exitCode, 7);
    assert.deepEqual(events.at(-1), [9, 6, 0]);
});

test('F_DUPFD shares the file offset but keeps independent descriptor flags', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    bytes.set(new TextEncoder().encode('/sbin/init\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        const fd = file(5, 4096, 0);
        assert.equal(file(62, fd, 0, 10), 10);
        assert.equal(file(62, 10, 2, 1), 0);
        assert.equal(file(62, fd, 1), 0);
        assert.equal(file(3, fd, 4352, 1), 1);
        assert.equal(file(6, fd), 0);
        assert.equal(file(3, 10, 4353, 3), 3);
        assert.deepEqual([...bytes.slice(256, 260)], [127, 69, 76, 70]);
    }});
});

test('only the init worker has twelve additional service child slots', pi, async () => {
    const {vm} = guest(cpu);
    await run({vm, enter(sys) {
        assert.equal(sys.config(3), 13);
        sys.initServices();
        assert.equal(sys.config(3), 25);
        for (let pid = 2; pid <= 25; pid++) assert.equal(sys.fork32(0, 0), pid);
        assert.equal(sys.fork32(0, 0), -11);
        for (let pid = 25; pid >= 2; pid--) sys.finishChild(-1);
        assert.equal(sys.identity(20), 1n);
    }});
});

test('fork isolates descriptor flags, shares offsets and exposes one wait record', pi, async () => {
    const runtime = guest(cpu);
    const {vm} = runtime;
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    bytes.set(new TextEncoder().encode('/sbin/init\0'));
    runtime.enter = sys => {
        const fd = sys.fileCall(5, 4096, 0);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(sys.identity(20), (1n << 32n) | 2n);
        assert.equal(sys.fileCall(3, fd, 5120, 1), 1);
        assert.equal(sys.fileCall(62, fd, 2, 1), 0);
        assert.equal(sys.fork32(0, 0), 3);
        assert.equal(sys.identity(20), (2n << 32n) | 3n);
        assert.equal(sys.fork32(0, 0), 4);
        for (let pid = 5; pid <= 13; pid++) assert.equal(sys.fork32(0, 0), pid);
        assert.equal(sys.fork32(0, 0), -11);
        for (let pid = 13; pid >= 5; pid--) {
            sys.finishChild(0);
            assert.equal(sys.wait32(0, pid, 4352, 1), 0);
        }
        sys.finishChild(42);
        assert.equal(sys.wait32(0, 4, 4352, 1), 0);
        sys.finishChild(7);
        assert.equal(sys.wait32(0, 3, 4352, 1), 0);
        sys.finishChild(23);
        assert.equal(sys.identity(20), 1n);
        assert.equal(sys.fileCall(62, fd, 1), 0);
        assert.equal(sys.fileCall(3, fd, 5121, 3), 3);
        assert.deepEqual([...bytes.slice(1024, 1028)], [127, 69, 76, 70]);
        assert.equal(sys.wait32(0, 2, 8192, 1), -14);
        assert.equal(sys.wait32(0, 2, 4352, 129), 0);
        assert.equal(view.getUint32(268, true), 2);
        assert.equal(view.getUint32(276, true), 23);
        assert.equal(sys.wait32(7, 0, 4352, 1), 0);
        assert.equal(sys.wait32(7, 0, 4352, 1), -10);
    };
    await run(runtime);
});

test('PI ls enumerates the socket configuration directory', pi, async () => {
    const {result} = await run(guest(cpu, undefined, ['/usr/bin/ls', '/etc/sock2path.d']));
    assert.equal(result.exitCode, 0);
    assert.deepEqual(result.output.trim().split(/\s+/), [
        'driver%2Fnetwork%2Fbpf', 'driver%2Fnetwork%2Fsdp', 'system%2Fkernel'
    ]);
});

test('getdents resumes on record boundaries and lstat distinguishes the shell link', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const put = path => page.set(new TextEncoder().encode(path + '\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        put('/sbin/sh');
        assert.equal(file(216, 4096, 4352), 0);
        assert.equal(data.getUint32(280, true) & 0xf000, 0xa000);
        assert.equal(file(215, 4096, 4352), 0);
        assert.equal(data.getUint32(280, true) & 0xf000, 0x8000);
        put('/etc/sock2path.d');
        const fd = file(5, 4096, 0x2004);
        assert.equal(file(213, fd, 4352, 8), -22);
        assert.equal(file(213, fd, 4352, 24), 24);
        assert.equal(page[274], 46);
        assert.equal(page[275], 0);
        assert.equal(file(213, fd, 4352, 24), 24);
        assert.equal(page[275], 46);
        assert.ok(file(213, fd, 4352, 2048) > 0);
        assert.equal(file(213, fd, 4352, 2048), 0);
    }});
});

test('small directory reads retain all entries across the PI /lib block boundary', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    new Uint8Array(data.buffer, data.byteOffset, 5).set(new TextEncoder().encode('/lib\0'));
    await run({vm, enter(sys) {
        const fd = sys.fileCall(5, 4096, 0);
        let last = 0, entries = 0;
        while (entries < 512) {
            const n = sys.fileCall(213, fd, 4352, 192);
            assert.ok(n >= 0);
            if (!n) break;
            for (let i = 0; i < n;) {
                const pos = Number(data.getBigUint64(256 + i + 8, true));
                assert.ok(pos > last);
                last = pos;
                const length = data.getUint16(256 + i + 16, true);
                assert.ok(length >= 24 && i + length <= n);
                i += length;
                entries++;
            }
        }
        assert.equal(entries, 192);
        assert.ok(last > 4096);
    }});
});

test('daemon setup can redirect descriptors and inspect the archive filesystem', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const put = path => page.set(new TextEncoder().encode(path + '\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        assert.equal(sys.fileLimit(4352), 0);
        assert.equal(data.getUint32(256, true), 256);
        assert.equal(sys.setLimit(5, 4352), 0);
        data.setUint32(260, 262144, true);
        assert.equal(sys.setLimit(5, 4352), -1);
        assert.equal(sys.setLimit(5, 8192), -14);
        put('/');
        assert.equal(file(12, 4096), 0);
        put('/sbin/init');
        assert.equal(file(12, 4096), -20);
        const fd = file(5, 4096, 0);
        assert.equal(file(219, fd, 4352), 0);
        assert.equal(data.getUint32(256, true), 4096);
        put('/dev/null');
        const nul = file(5, 4096, 2);
        assert.equal(file(62, nul, 9, 256), -9);
        assert.equal(file(62, nul, 36, fd), fd);
        assert.equal(file(62, fd, 1), 1);
        assert.equal(file(62, nul, 9, 1), 1);
        assert.equal(file(6, nul), 0);
        assert.equal(sys.consoleFd(fd), 0);
        assert.equal(file(3, fd, 4096, 5), 0);
        assert.equal(file(4, 1, 4096, 5), 5);
        assert.equal(sys.consoleSize(), 0);
    }});
});

test('suspended LWPs resume with independent masks and park until woken', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true); // GS in mcontext.gregs
        data.setUint32(8, 2, true);
        assert.equal(sys.createLwp(8192, 128, 5120), -14);
        assert.equal(sys.createLwp(4096, 128, 8192), -14);
        assert.equal(sys.createLwp(4096, 128, 5120), 2);
        assert.equal(data.getUint32(1024, true), 2);
        assert.equal(sys.switchLwp(0), 0);
        assert.equal(sys.continueLwp(2, 0), 0);
        assert.equal(sys.userTime(19n), 19n);
        assert.equal(sys.park(0), 2);
        assert.equal(sys.userTime(7n), 7n);
        assert.equal(sys.identity(164), 2n);
        assert.equal(sys.lwpMask(3, 0, 0, 0, 0), 2n);
        assert.equal(sys.switchLwp(0), 0);
        assert.equal(sys.suspendLwp(1), 0);
        assert.equal(sys.unpark(1, 0), 0);
        assert.equal(sys.switchLwp(0), 0);
        assert.equal(sys.continueLwp(1, 0), 0);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.userTime(0n), 19n);
        assert.equal(sys.lwpMask(3, 0, 0, 0, 0), 0n);
        assert.equal(sys.unpark(1, 0), 0);
        assert.equal(sys.park(0), 2);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.park(0), 2);
    }});
});

test('process contract activation survives close and latest snapshots the fork terms', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const put = name => page.set(new TextEncoder().encode('/system/contract/process/' + name + '\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        put('latest');
        assert.equal(file(225, 4096, 0), -2);
        put('template');
        const fd = file(225, 4096, 2);
        assert.equal(file(62, fd, 9, 255), 255);
        assert.equal(file(6, fd), 0);
        const set = id => {
            data.setUint32(256, id, true);
            return file(54, 255, 0x63747403, 4352);
        };
        data.setUint32(260, 8, true);
        data.setUint32(264, 4608, true);
        const cookie = 0xaabbccddeeff0011n;
        data.setBigUint64(512, cookie, true);
        assert.equal(set(1), -22);
        assert.equal(set(102), 0);
        assert.equal(file(54, 255, 0x63747400, 0), 0);
        assert.equal(file(6, 255), 0);
        assert.equal(sys.fork32(0, 0), 2);
        put('latest');
        assert.equal(file(225, 4096, 0), -2);
        sys.finishChild(0);
        const latest = file(225, 4096, 0);
        assert.equal(file(54, latest, 0x63747300, 5120), 0);
        assert.equal(data.getUint32(1024, true), 1);
        assert.equal(data.getUint32(1036, true), 1);
        assert.equal(data.getBigUint64(1080, true), cookie);
    }});
});

test('daemon pipe transfers a byte across fork and reports EOF on final close', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        assert.equal(file(42, 8190, 0), -14);
        assert.equal(file(42, 4096, 1), -22);
        assert.equal(file(42, 4096, 0x800000), 0);
        const a = data.getInt32(0, true), b = data.getInt32(4, true);
        assert.deepEqual([a, b], [3, 4]);
        assert.equal(file(62, a, 1), 1);
        assert.equal(sys.consoleFd(a), 0);
        assert.equal(file(62, a, 4, 0x82), 0);
        assert.equal(file(62, a, 3), 0x82);
        data.setInt32(32, a, true);
        data.setInt16(36, 1, true); // POLLIN
        assert.equal(sys.pollFiles(4128, 1, 1), 0);
        assert.equal(file(3, a, 4352, 1), -11);
        assert.equal(file(4, a, 4096, 2), 2);
        assert.equal(file(3, b, 4352, 1), 1);
        assert.equal(page[256], a);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(file(6, a), 0);
        assert.equal(file(4, b, 4100, 1), 1);
        sys.finishChild(0);
        assert.equal(file(6, b), 0);
        assert.equal(sys.pollFiles(4128, 1, 1), 1);
        assert.equal(data.getInt16(38, true), 0x11); // POLLIN | POLLHUP
        assert.equal(file(3, a, 8192, 1), -14);
        assert.equal(file(3, a, 4352, 1), 1);
        assert.equal(page[256], b);
        assert.equal(file(3, a, 4352, 1), 0);
        assert.equal(file(4, a, 4096, 1), -32);
        assert.equal(sys.seek(a, 0n, 0), -29);
    }});
});

test('flock follows an open description through dup and fork until its final close', pi, async () => {
    for (const bits of [32, 64]) {
        const {vm} = guest(cpu);
        const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
        const data = new DataView(page.buffer, page.byteOffset);
        page.set(new TextEncoder().encode('/var/run/img.test.import.lock\0'));
        for (const [i, name] of ['swap', '/var/run', 'tmpfs'].entries())
            page.set(new TextEncoder().encode(name + '\0'), 64 + 16 * i);
        await run({vm, enter(sys) {
            const file = sys.fileCall;
            sys.commitExec(bits);
            assert.equal(sys.shellRun(), 0);
            assert.equal(sys.mountUfs(4160, 4176, 384, 4192, 0, 0, 5000), -16);
            const a = file(5, 4096, 0x502, 0o600), b = file(5, 4096, 0);
            const dup = file(62, a, 0, 9);
            assert.ok(a >= 3 && b > a && dup > b);
            const lock = (fd, type, cmd = 53) => {
                data.setUint16(256, type, true);
                return file(62, fd, cmd, 4352);
            };
            assert.equal(lock(a, 2), 0);
            assert.equal(lock(b, 1), -11);
            assert.equal(lock(b, 1, 14), 0);
            assert.equal(data.getInt32(bits === 64 ? 284 : 272, true), -1);
            assert.equal(file(6, a), 0);
            assert.equal(sys.fork32(0, 0), 2);
            assert.equal(lock(dup, 2), 0);
            assert.equal(lock(b, 1), -11);
            sys.finishChild(0);
            assert.equal(lock(b, 1), -11);
            assert.equal(file(6, dup), 0);
            assert.equal(lock(b, 2), 0); // flock allows exclusive locks on read-only files
            assert.equal(lock(b, 3), 0);
            assert.equal(lock(b, 1, 6), 0);
            assert.equal(lock(b, 2), -11); // POSIX lock still conflicts
            assert.equal(lock(b, 3, 6), 0);
            page.fill(0, 256); // the 32-bit PID overlaps flock64's length
            assert.equal(lock(b, 1, bits === 32 ? 56 : 54), 0);
            data.setUint16(258, 1, true);
            assert.equal(lock(b, 2), -22);
        }});
    }
});

test('native file locks share ownership with i386 large-file calls', pi, async () => {
    for (const bits of [32, 64]) {
        const {vm} = guest(cpu);
        const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
        const data = new DataView(page.buffer, page.byteOffset, page.length);
        page.set(new TextEncoder().encode('/tmp/lock\0'));
        await run({vm, enter(sys) {
            const file = sys.fileCall;
            sys.commitExec(bits);
            const fd = file(5, 4096, 0x502, 0o600);
            const lock = (op, addr = 4352) => file(62, fd, op, addr);
            data.setUint16(256, 2, true);
            assert.equal(lock(6, 8192), -14);
            data.setUint16(258, 1, true); // lockf starts at SEEK_CUR
            assert.equal(lock(7), 0);
            assert.equal(file(4, fd, 4096, 1), 1);
            assert.equal(lock(7), -48); // not a whole-file request
            data.setUint16(258, 0, true);
            // Native PID bytes are not part of the locked range.
            const pid = bits === 64 ? 28 : 16;
            data.setUint32(256 + pid, 91, true);
            assert.equal(lock(6), 0);
            assert.equal(sys.fork32(0, 0), 2);
            assert.equal(lock(7), -11);
            assert.equal(lock(14), 0);
            assert.equal(data.getUint32(256 + pid, true), 1);
            sys.finishChild(0);
            data.setUint16(256, 3, true);
            assert.equal(lock(6), 0);
            data.setUint16(256, 2, true);
            assert.equal(lock(14), 0);
            assert.equal(data.getUint16(256, true), 3);
            page.fill(0, 256);
            data.setUint16(256, 2, true);
            data.setUint32(264, 1, true);
            assert.equal(lock(6), -48);
            if (bits === 32) {
                data.setUint32(264, 0, true);
                assert.equal(lock(34), 0);
                assert.equal(sys.fork32(0, 0), 3);
                assert.equal(lock(6), -11);
                sys.finishChild(0);
            }
        }});
    }
});

test('whole-file locks are process-owned and close releases the lock', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    page.set(new TextEncoder().encode('/etc/svc/volatile/tmp\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        const fd = file(225, 4096, 0x22502, 0o600);
        assert.equal(fd, 3);
        assert.equal(file(58, fd, 2), 0);
        assert.equal(file(58, fd, 9), -22);
        assert.equal(file(58, 99, 2), -9);
        data.setUint16(256, 1, true);
        assert.equal(file(62, fd, 34, 4352), 0);
        assert.equal(sys.fork32(0, 0), 2);
        data.setUint16(256, 2, true);
        assert.equal(file(62, fd, 34, 4352), -11);
        assert.equal(file(62, fd, 33, 4352), 0);
        assert.equal(data.getUint16(256, true), 1);
        assert.equal(data.getUint32(280, true), 1);
        sys.finishChild(0);
        assert.equal(file(6, fd), 0);
        const newfd = file(225, 4096, 0x109, 0o600);
        assert.equal(file(4, newfd, 4096, 1), 1);
        assert.equal(sys.seek(newfd, 0n, 0), 0);
        assert.equal(file(4, newfd, 4096, 1), 1);
        assert.equal(sys.seek(newfd, 0n, 2), 2);
        data.setUint16(256, 2, true);
        assert.equal(file(62, newfd, 33, 4352), 0);
        assert.equal(data.getUint16(256, true), 3);
    }});
});

test('imgadm can atomically replace, list and remove volatile image manifests', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'mkdir /var/imgadm && mkdir /var/imgadm/images && cd /var/imgadm/images && ' +
        'print original >zones-id.json && print newer >.tmp && mv .tmp zones-id.json && ' +
        'ls -la /var/imgadm/images && cat zones-id.json && rm zones-id.json && ' +
        'cd / && rmdir /var/imgadm/images']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.match(result.output, / zones-id\.json\nnewer\n$/);
    assert.deepEqual(result.failures, []);
});

test('image metadata is session local and standard input follows guest pipes', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const path = name => page.set(new TextEncoder().encode(name + '\0'));
    await run({vm, enter({fileCall: file}) {
        for (const name of ['/var/imgadmX', '/var/elsewhere']) {
            path(name);
            assert.equal(file(80, 4096, 0o755), -30);
        }
        path('/var/imgadm');
        assert.equal(file(80, 4096, 0o755), 0);
        assert.equal(file(80, 4096, 0o755), -17);
        const search = 0x200000;
        const dir = file(5, 4096, search | 0x800000);
        assert.ok(dir >= 3);
        assert.equal(file(3, dir, 4608, 1), -9);
        assert.equal(file(4, dir, 4608, 1), -9);
        assert.equal(file(58, dir, 2), 0);
        assert.equal(file(6, dir), 0);
        path('/var/imgadm/images');
        assert.equal(file(80, 4096, 0o755), 0);
        for (const name of ['images/x/y', 'images/../outside', 'imagesX/file']) {
            path('/var/imgadm/' + name);
            assert.equal(file(5, 4096, 0x102, 0o600), -30);
        }
        path('/var/imgadm/images/unsupported');
        assert.equal(file(80, 4096, 0o755), -48);
        path('/var/imgadm/../escape');
        assert.equal(file(5, 4096, 0x102, 0o600), -30);
        path('/var/imgadm/imgadm.conf');
        const fd = file(225, 4096, 0x502, 0o600);
        assert.ok(fd >= 3);
        assert.equal(file(4, fd, 4096, 3), 3);
        assert.equal(file(5, 4096, search), -20);
        const reader = file(5, 4096, 0x800080, 0);
        assert.ok(reader >= 3);
        assert.equal(file(62, reader, 3), 0x80);
        assert.equal(file(4, reader, 4096, 3), -9);
        assert.equal(file(3, reader, 4608, 3), 3);
        assert.deepEqual(page.slice(512, 515), page.slice(0, 3));
        assert.equal(file(6, reader), 0);
        assert.equal(file(93, fd, 0o644), 0);
        assert.equal(file(93, fd, 0o4755), -48);
        assert.equal(file(6, fd), 0);
        assert.equal(file(93, fd, 0o600), -9);
        assert.equal(file(215, 4096, 4608), 0);
        assert.equal(new DataView(page.buffer, page.byteOffset).getUint32(512 + 24, true) & 0o777, 0o644);
        path('/sbin/init');
        const elf = file(5, 4096, 0);
        assert.ok(elf >= 3);
        assert.equal(file(93, elf, 0o600), -30);
    }});
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c',
        'print payload | /usr/bin/cat /dev/stdin']);
    shell.mountUsr = true;
    const {result} = await run(shell, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.equal(result.output, 'payload\n');
});

test('libc can size credentials from the generated privilege tables', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    await run({vm, enter(sys) {
        assert.equal(sys.processInfo(82, 2, 0, 0, 4096, 4096), 0);
        assert.equal(data.getUint32(0, true), 28);
        assert.equal(data.getUint32(8, true), 4);
        assert.equal(data.getUint32(12, true), 4);
        assert.ok(new TextDecoder().decode(page).includes('file_read'));
        assert.equal(sys.processInfo(227, 2, 0, 4, 4096, 8), 16);
        assert.equal(data.getBigUint64(0, true), 0xffffffffffffffffn);
        assert.equal(data.getUint32(8, true), 4);
    }});
});

test('kernel event registration requires a live attachment owned by this process', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    page.set(new TextEncoder().encode('/var/run/sysevent_door\0'));
    page.set(new TextEncoder().encode('namefs\0'), 128);
    await run({vm, enter(sys) {
        const file = sys.fileCall, ctl = sys.doorControl;
        page.set(new TextEncoder().encode('swap\0'), 384);
        page.set(new TextEncoder().encode('/var/run\0'), 416);
        page.set(new TextEncoder().encode('tmpfs\0'), 448);
        assert.equal(sys.mountUfs(4480, 4512, 384, 4544, 0, 0, 5000), 0);
        const events = (op, addr = 0) => sys.processInfo(152, 15, op, addr);
        assert.equal(events(2, 4096), -2);
        assert.equal(events(2, 4224), -48);
        assert.equal(events(5), -22); // empty MODEVENTS_POST_EVENT
        const fd = ctl(0, 42, 7, 0xc1);
        data.setInt32(256, fd, true);
        const node = file(5, 4096, 0x502, 0o644);
        assert.equal(file(6, node), 0);
        assert.equal(sys.attachDoor(0, 4096, 0x804, 4224, 4352, 4), 0);
        assert.equal(events(0), -6);
        assert.equal(events(2, 4096), 0);
        assert.equal(events(0), 0);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(events(2, 4096), -1);
        assert.equal(events(0), -1);
        assert.equal(sys.processInfo(37, 1, 16), -1); // no launcher signal to PID 1
        sys.finishChild(0);
        assert.equal(ctl(1, fd), 0);
        assert.equal(events(0), -2);
    }});
});

test('mounted /var/run supports service subtrees and checks every parent', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const f = sys.fileCall;
        function path(name) {
            page.set(new TextEncoder().encode('/var/run/' + name + '\0'));
            return 4096;
        }
        assert.equal(f(80, path('svc'), 0o755), -30);
        assert.equal(sys.shellRun(), 0);
        assert.equal(f(80, path('svc/missing'), 0o755), -2);
        assert.equal(f(80, path('svc'), 0o755), 0);
        assert.equal(f(80, path('svc/private'), 0o700), 0);
        assert.equal(f(80, path('svc/private/state'), 0o755), 0);
        for (const name of ['svc/../escape', 'svc/./escape', 'svc/private/..'])
            assert.equal(f(80, path(name), 0o755), -22);
        assert.equal(f(80, path('svc/' + 'x'.repeat(256)), 0o755), -78);
        for (const name of ['svc/key', 'svc/private/state/file']) {
            const fd = f(5, path(name), 0x502, name === 'svc/key' ? 0o600 : 0o644);
            assert.ok(fd >= 3);
            assert.equal(f(6, fd), 0);
        }
        assert.equal(f(80, path('svc/key/no'), 0o755), -20);
        assert.equal(f(79, path('svc/private')), -93);
        assert.equal(sys.methodCred(46, 66), 0);
        assert.equal(sys.methodCred(23, 66), 0);
        assert.equal(f(5, path('svc/key'), 0), -13);
        assert.ok(f(5, path('svc/private/state/file'), 0) < 0);
        assert.equal(f(80, path('svc/public'), 0o755), -1);
    }});
});

test('legacy subscribers attach callback doors before requesting zone and ZFS classes', pi, async () => {
    for (const feed of ['EC_zone', 'EC_zfs ESC_ZFS_history_event']) {
        const requests = [];
        const runtime = guest(cpu, (_, call, args, vm) => {
            if (call !== 152 || args[0] !== 15 || args[1] !== 6) return;
            const raw = Uint8Array.from({length:20}, (_, i) => vm.load8(args[4] + i));
            const [size, , id, op, type] = new Uint32Array(raw.buffer);
            requests.push({op, id, type, size});
        }, ['/sbin/sh', '-c', '/usr/sbin/sysevent -rj ' + feed]);
        runtime.multi = runtime.mountUsr = true;
        const {result} = await run(runtime, 128);
        assert.ok(result.servers.includes(2));
        assert.equal(JSON.parse(result.output).type, 'ready');
        assert.deepEqual(result.failures, []);
        assert.deepEqual(requests.map(r => r.op), [3, 5, 0]);
        assert.equal(requests[2].type, 0);
        assert.equal(requests[2].id, 1);
        assert.ok(requests[2].size > 0);
        assert.ok(result.attachments.some(d =>
            d.path === '/var/run/sysevent_channels/syseventd_channel/1'));
    }
});

test('unsupported legacy filters never signal ready', pi, async () => {
    for (const feed of ['EC_zfs', 'EC_zfs ESC_ZFS_pool_destroy', 'EC_zone ESC_zone_config_create']) {
        const runtime = guest(cpu, undefined, ['/sbin/sh', '-c', '/usr/sbin/sysevent -rj ' + feed]);
        runtime.multi = runtime.mountUsr = true;
        const {result} = await run(runtime, 128);
        assert.equal(result.exitCode, 2, result.output);
        assert.match(result.output, /sysevent_subscribe_event: Operation not supported/);
        assert.doesNotMatch(result.output, /ready/);
    }
});

test('stock syseventd notifies its launcher and retains its kernel door', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'export SMF_FMRI=svc:/system/filesystem/minimal:default; ' +
        '/lib/svc/method/fs-minimal && export SMF_FMRI=svc:/system/sysevent:default && ' +
        '/lib/svc/method/svc-syseventd start']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    const door = result.attachments.find(e => e.path === '/var/run/sysevent_door');
    assert.ok(door && result.servers.includes(door.pid));
});

test('stock hotplugd serves requests while its main LWP waits on a semaphore', pi, async () => {
    const lines = ['export SMF_FMRI=svc:/system/filesystem/minimal:default; ' +
        '/lib/svc/method/fs-minimal && export SMF_FMRI=svc:/system/hotplug:default && ' +
        '/lib/svc/method/svc-hotplug || exit 1',
        'hotplug list', 'hotplug list', 'ps -ef', 'exit'];
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], () => lines.shift());
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    const door = result.attachments.find(e => e.path === '/var/run/hotplugd_door');
    assert.ok(door && result.servers.includes(door.pid));
    assert.ok(result.doorCalls >= 2);
    // The worker has no hotplug hardware. Both requests must reach the service.
    assert.equal(result.output.match(/there are no connections to display/g)?.length, 2);
    assert.match(result.output, new RegExp('\\n\\s*root\\s+' + door.pid + '\\s+1\\s+.* /usr/lib/hotplugd'));
});

test('door controls and namefs attachments share descriptor identity', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    page.set(new TextEncoder().encode('/etc/svc/volatile/server\0'));
    page.set(new TextEncoder().encode('namefs\0'), 128);
    await run({vm, enter(sys) {
        const file = sys.fileCall, ctl = sys.doorControl;
        assert.equal(ctl(0, 42, 7, 0x11), -22);
        const fd = ctl(0, 42, 7, 0xc1);
        assert.equal(file(62, fd, 1), 1);
        assert.equal(ctl(12, fd, 3, 8), 0);
        assert.equal(ctl(12, fd, 2, 7), -22);
        assert.equal(ctl(12, fd, 2, 16), 0);
        assert.equal(ctl(12, fd, 1, 1), -48);
        assert.equal(ctl(11, fd, 2, 4352), 0);
        assert.equal(data.getUint32(256, true), 16);
        data.setInt32(256, fd, true);
        const attach = () => sys.attachDoor(0, 4096, 0x804, 4224, 4352, 4);
        assert.equal(attach(), -2);
        const node = file(5, 4096, 0x502, 0o644);
        assert.equal(file(6, node), 0);
        assert.equal(attach(), 0);
        assert.equal(attach(), -16);
        const client = file(5, 4096, 0);
        assert.equal(file(215, 4096, 4608), 0);
        assert.equal(data.getUint32(536, true) & 0xf000, 0xd000);
        assert.equal(ctl(2, client, 4608), 0);
        assert.equal(data.getUint32(512, true), 1);
        assert.equal(data.getBigUint64(516, true), 42n);
        assert.equal(data.getBigUint64(524, true), 7n);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(ctl(1, client), -1);
        sys.finishChild(0);
        assert.equal(ctl(1, fd), 0);
        assert.equal(ctl(2, fd, 4608), -9);
        assert.equal(ctl(2, client, 4608), 0);
        assert.ok(data.getUint32(532, true) & 8);
    }});
});

test('a parked server retains its descriptor while its launcher exits', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        assert.equal(sys.parkServer(), -22);
        assert.equal(file(42, 4096, 0), 0);
        const a = data.getInt32(0, true), b = data.getInt32(4, true);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(sys.fork32(0, 0), 3);
        assert.equal(file(6, a), 0);
        assert.equal(file(4, b, 4096, 1), 1);
        assert.equal(sys.parkServer(), 0);
        assert.equal(sys.identity(20), 1n << 32n | 2n);
        assert.equal(file(3, a, 4352, 1), 1);
        sys.finishChild(0);
        assert.equal(sys.wait32(0, 2, 4352, 1), 0);
        assert.equal(file(6, b), 0);
        assert.equal(file(3, a, 4352, 1), -11);
        assert.equal(sys.fork32(0, 0), 4);
        assert.equal(sys.fork32(0, 0), 5);
        sys.finishChild(0);
        sys.finishChild(0);
        assert.equal(file(3, a, 4352, 1), -11);
    }});
});

test('process bundle delivers critical exit status and supports reset and ack', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const put = name => page.set(new TextEncoder().encode('/system/contract/process/' + name + '\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        put('template');
        const template = file(225, 4096, 2);
        data.setUint32(256, 100, true);
        data.setUint32(260, 8, true);
        data.setUint32(264, 4608, true);
        data.setBigUint64(512, 4n, true);
        assert.equal(file(54, template, 0x63747403, 4352), 0);
        assert.equal(file(54, template, 0x63747400, 0), 0);
        assert.equal(sys.fork32(0, 0), 2);
        sys.finishChild(23);
        put('pbundle');
        const bundle = file(225, 4096, 0);
        const read = () => file(54, bundle, 0x63746502, 5120);
        assert.equal(read(), 0);
        assert.equal(data.getUint32(1024, true), 1);
        assert.equal(data.getUint32(1048, true), 4);
        assert.equal(data.getUint32(1052, true), 96);
        data.setUint32(1064, 6144, true);
        assert.equal(read(), 0);
        assert.equal(data.getUint32(2048 + 44, true), 2);
        assert.equal(data.getUint32(2048 + 84, true), 23 << 8);
        assert.equal(read(), -11);
        assert.equal(file(54, bundle, 0x63746500), 0);
        assert.equal(read(), 0);
        put('1/ctl');
        const ctl = file(225, 4096, 1);
        assert.equal(file(54, ctl, 0x63746301, 5128), 0);
        assert.equal(file(54, bundle, 0x63746500), 0);
        assert.equal(read(), -11);
    }});
});

test('event ports deliver one-shot pipe readiness and discard closed watches', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter({portCall: port, fileCall: file}) {
        const fd = port(0x100);
        assert.equal(file(42, 4096, 0), 0);
        const a = data.getUint32(0, true), b = data.getUint32(4, true);
        const get = () => port(6, fd, 4224, 5, 1, 5120);
        assert.equal(port(1, fd, 4, a, 1, 42), 0);
        assert.equal(get(), -62);
        assert.equal(file(4, b, 4096, 1), 1);
        assert.equal(get(), 1);
        assert.equal(data.getUint32(128, true), 1);
        assert.equal(data.getUint16(132, true), 4);
        assert.equal(data.getUint32(136, true), a);
        assert.equal(data.getUint32(140, true), 42);
        assert.equal(get(), -62);
        assert.equal(port(1, fd, 4, a, 1, 42), 0);
        assert.equal(port(2, fd, 4, a), 0);
        assert.equal(get(), -62);
        assert.equal(port(1, fd, 4, a, 1, 42), 0);
        assert.equal(file(6, a), 0);
        assert.equal(get(), -62);
        assert.equal(port(1, fd, 4, b, 1, 99), 0);
        assert.equal(get(), 1);
        assert.equal(data.getUint32(128, true), 16);
    }});
});

test('file ports deliver one-shot tmpfs changes only to the registering process', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, 4096);
    const path = (address, s) => page.set(new TextEncoder().encode(s + '\0'), address - 4096);
    const name = 4096, dest = 4224, obj = 4352, out = 4480;
    path(name, '/tmp/.sysinfo.json');
    path(dest, '/tmp/next');
    await run({vm, enter(sys) {
        const port = sys.portCall, file = sys.fileCall, fd = port(0x100);
        const get = () => port(5, fd, out, 0, 0, 5120);
        function watch(target, mask = 2, address = obj) {
            data.setUint32(address - 4096 + 36, target, true); // file_obj32.fo_name
            return port(1, fd, 7, address, mask, 0xcafe);
        }
        function event(bits, address = obj, offset = 0) {
            const at = out - 4096 + offset;
            assert.equal(data.getUint32(at, true), bits);
            assert.equal(data.getUint16(at + 4, true), 7);
            assert.equal(data.getUint32(at + 8, true), address);
            assert.equal(data.getUint32(at + 12, true), 0xcafe);
        }
        assert.equal(watch(name), -2);
        const a = file(5, name, 0x502, 0o600);
        const b = file(5, dest, 0x502, 0o600);
        assert.ok(a >= 0 && b >= 0);
        assert.equal(port(1, fd, 7, 8192, 2), -14);
        assert.equal(watch(8192), -14);
        for (const p of ['/etc/passwd', '/tmp/../etc/passwd', '/tmp/a/b', '/var/tmp/other']) {
            path(4608, p);
            assert.equal(watch(4608), -48);
        }
        for (const mask of [0, 1, 3, 4, 16]) assert.equal(watch(name, mask), -48);
        assert.equal(watch(name), 0);
        assert.equal(file(4, a, 8192, 1), -14);
        assert.equal(get(), -62);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(file(4, a, name, 1), 1);
        assert.equal(get(), -62);
        assert.equal(port(2, fd, 7, obj), -2);
        sys.finishChild(0);
        assert.equal(port(5, fd, 8192), -14);
        assert.equal(get(), 0);
        event(2);
        assert.equal(file(4, a, name, 1), 1);
        assert.equal(get(), -62);
        assert.equal(watch(name, 0x100000), 0);
        assert.equal(file(4, a, name, 1), 1);
        assert.equal(get(), -62);
        assert.equal(file(6, file(5, name, 0x201)), 0);
        assert.equal(get(), 0);
        event(0x100000);
        data.setUint32(obj - 4096 + 8, 1, true); // stat mtime already stale
        assert.equal(watch(name), 0);
        assert.equal(get(), 0);
        event(2);
        data.setUint32(obj - 4096 + 8, 0, true);
        assert.equal(watch(name), 0);
        assert.equal(watch(dest, 2, obj + 64), 0);
        assert.equal(file(134, name, name), 0);
        assert.equal(get(), -62);
        assert.equal(file(134, name, dest), 0);
        assert.equal(port(6, fd, out, 2, 2, 5120), 2);
        event(64);
        event(32, obj + 64, 16);
        assert.equal(watch(dest), 0);
        assert.equal(file(4, b, name, 1), 1); // old unlinked handle
        assert.equal(get(), -62);
        assert.equal(file(10, dest), 0);
        assert.equal(get(), 0);
        event(16);
        assert.equal(file(6, file(5, name, 0x502, 0o600)), 0);
        assert.equal(watch(name), 0);
        assert.equal(port(2, fd, 7, obj), 0);
        assert.equal(file(10, name), 0);
        assert.equal(get(), -62);
        assert.equal(file(6, file(5, name, 0x502, 0o600)), 0);
        for (let i = 0; i < 64; i++) assert.equal(watch(name, 2, 5120 + i * 40), 0);
        assert.equal(watch(name), -11);
        assert.equal(file(62, fd, 0, 10), 10);
        assert.equal(file(6, 10), 0);
        assert.equal(watch(name), -11); // original descriptor still owns them
        assert.equal(file(10, name), 0);
        assert.equal(file(6, fd), 0);
        assert.equal(port(0x100), fd);
        assert.equal(get(), -62);
        assert.equal(file(6, file(5, name, 0x502, 0o600)), 0);
        assert.equal(watch(name), 0);
    }});
});

test('stock fswatcher reports tmpfs creation, modification, replacement and final deletion', pi, async () => {
    const script = [
        'export SMF_FMRI=svc:/system/filesystem/minimal:default',
        '/lib/svc/method/fs-minimal || exit 1',
        'p=/tmp/.sysinfo.json',
        '( echo 1 WATCH /tmp; sleep .03; echo initial >$p; sleep .03',
        'echo 2 WATCH $p; sleep .03; echo changed >>$p; sleep .03',
        'echo newer >/tmp/n; sleep .03; mv /tmp/n $p; sleep .03',
        'rm $p; sleep .03; echo 3 STATUS; sleep .03 ) | /usr/vm/sbin/fswatcher -jr'
    ].join('\n');
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c', script]);
    runtime.mountUsr = true;
    // Advance only at idle so each sleep yields a turn to the other process.
    let ms = 0;
    const {result} = await run(runtime, 128, {
        now: () => ms,
        idle(ns) { ms += Math.ceil(Number(ns) / 1e6); }
    });
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    const rows = result.output.split('\n').filter(s => s.startsWith('{')).map(s => JSON.parse(s));
    const replies = rows.filter(e => e.type === 'response');
    assert.deepEqual(replies.map(e => [e.key, e.code]), [[1, 0], [2, 0], [3, 0]]);
    assert.deepEqual(replies[2].data.files, ['/tmp']);
    const events = rows.filter(e => e.type === 'event');
    assert.deepEqual(events.filter(e => e.pathname === '/tmp').map(e => e.revents), [2, 2, 2, 2]);
    assert.deepEqual(events.filter(e => e.pathname === '/tmp/.sysinfo.json')
        .map(e => [e.revents, e.final]), [[2, false], [32, false], [16, true]]);
});

test('event ports keep user events across fork and release them on final close', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const port = sys.portCall;
        const fd = port(0x100);
        assert.equal(fd, 3);
        assert.equal(port(5, fd, 4096, 0, 0, 4200), -62);
        assert.equal(port(5, fd, 4096, 0, 1000000000, 4200), -22);
        assert.equal(sys.fork32(0, 0), 2);
        for (let i = 0; i < 32; i++) assert.equal(port(3, fd, i, 0xcafe), 0);
        assert.equal(port(3, fd, 32, 0), -11);
        sys.finishChild(0);
        assert.equal(port(5, fd, 8192), -14);
        for (let i = 0; i < 32; i++) {
            assert.equal(port(5, fd, 4096), 0);
            assert.equal(data.getUint32(0, true), i);
            assert.equal(data.getUint16(4, true), 3);
            assert.equal(data.getUint32(12, true), 0xcafe);
        }
        assert.equal(port(3, fd, 42, 0), 0);
        assert.equal(sys.fileCall(6, fd), 0);
        assert.equal(port(5, fd, 4096), -9);
        assert.equal(port(0x100), fd);
        assert.equal(port(5, fd, 4096), -11);
    }});
});

test('amd64 timed park reads and clears both native timespec fields', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, async enter(sys) {
        sys.commitExec(64);
        const park = WebAssembly.promising(sys.park);
        assert.equal(await park(0, 8184), -14);
        data.setBigInt64(0, 1n << 60n, true);
        assert.equal(await park(0, 4096), -22);
        data.setBigInt64(0, 0n, true);
        data.setBigInt64(8, 1n << 32n, true);
        assert.equal(await park(0, 4096), -22);
        data.setBigInt64(8, 1000000n, true);
        const start = sys.monotonic();
        assert.equal(await park(0, 4096), -62);
        assert.ok(sys.monotonic() - start >= 1000000n);
        assert.equal(data.getBigInt64(0, true), 0n);
        assert.equal(data.getBigInt64(8, true), 0n);
    }});
});

test('timed park copies residual time, expires once, and idles with no runnable peer', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, async enter(sys) {
        const park = WebAssembly.promising(sys.park);
        assert.equal(await park(0, 8192), -14);
        data.setInt32(1024, -1, true);
        assert.equal(await park(0, 5120), -22);
        data.setInt32(1024, 0, true);
        data.setInt32(1028, 1000000, true);
        const start = sys.monotonic();
        assert.equal(await park(0, 5120), -62);
        assert.ok(sys.monotonic() - start >= 1000000n);
        assert.equal(data.getBigUint64(1024, true), 0n);
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true);
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        data.setInt32(1024, 60, true);
        assert.equal(await park(0, 5120), 2);
        assert.equal(sys.unpark(1, 0), 0);
        assert.ok(data.getInt32(1024, true) > 0);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.parkError(), 0);
        data.setInt32(1024, 0, true);
        data.setInt32(1028, 20000000, true);
        assert.equal(await park(0, 5120), 2);
        assert.equal(await park(0, 0), 1);
        assert.equal(sys.parkError(), -62);
        assert.equal(sys.parkError(), 0);
        assert.equal(data.getBigUint64(1024, true), 0n);
    }});
});

test('i386 and amd64 door peers exchange data using their own ABI', pi, async () => {
    for (const [client, server] of [[32, 64], [64, 32], [64, 64]]) {
        const {vm} = guest(cpu);
        const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
        const data = new DataView(page.buffer, page.byteOffset, page.length);
        const put = (offset, value) => data.setUint32(offset, value, true);
        const get = offset => data.getUint32(offset, true);
        const arg = client / 8, frame = server / 8;
        page.set(new TextEncoder().encode('/etc/svc/volatile/service\0'));
        page.set(new TextEncoder().encode('namefs\0'), 128);
        await run({vm, enter(sys) {
            const f = sys.fileCall;
            sys.commitExec(client);
            assert.equal(sys.fork32(0, 0), 2);
            sys.commitExec(server);
            const fd = sys.doorControl(0, 42, 7, 0xc1);
            assert.equal(f(6, f(5, 4096, 0x502, 0o644)), 0);
            put(256, fd);
            assert.equal(sys.attachDoor(0, 4096, 0x804, 4224, 4352, 4), 0);
            assert.equal(sys.parkServer(), 0);
            const door = f(5, 4096, 0);
            put(512, 4800);
            put(512 + arg, 4);
            put(512 + 4 * arg, 4864);
            put(512 + 5 * arg, 128);
            put(704, 0x12345678);
            if (client === 64) {
                put(516, 1);
                assert.equal(sys.beginCall(door, 4608), -14);
                put(516, 0);
                put(524, 1);
                assert.equal(sys.beginCall(door, 4608), -7);
                put(524, 0);
            }
            assert.equal(sys.beginCall(door, 4608), 2);
            const sp = Number(sys.dispatchCall(8192, 1024)) - 4096;
            assert.equal(sp % 16, 0);
            assert.equal(get(sp), 7);
            assert.equal(get(get(sp + frame) - 4096), 0x12345678);
            assert.equal(get(sp + 2 * frame), 4);
            assert.equal(get(sp + 5 * frame), 42);
            put(1024, 0xabcdef);
            assert.equal(sys.replyCall(5120, 4, 0), 0);
            assert.equal(sys.endCall(), 0);
            assert.equal(get(512), 4864);
            assert.equal(get(512 + arg), 4);
            assert.equal(get(512 + 4 * arg), 4864);
            assert.equal(get(768), 0xabcdef);
        }});
    }
});

test('door RPC switches processes and transfers the session descriptor on reply', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const get = addr => data.getUint32(addr - 4096, true);
    const put = (addr, value) => data.setUint32(addr - 4096, value, true);
    page.set(new TextEncoder().encode('/etc/svc/volatile/service\0'));
    page.set(new TextEncoder().encode('namefs\0'), 128);
    await run({vm, enter(sys) {
        const file = sys.fileCall, ctl = sys.doorControl;
        assert.equal(sys.fork32(0, 0), 2);
        const fd = ctl(0, 42, 7, 0xc1);
        assert.equal(ctl(12, fd, 3, 4), 0);
        assert.equal(file(6, file(5, 4096, 0x502, 0o644)), 0);
        put(4352, fd);
        assert.equal(sys.attachDoor(0, 4096, 0x804, 4224, 4352, 4), 0);
        assert.equal(sys.parkServer(), 0);
        const client = file(5, 4096, 0);
        put(7000, 12);
        put(7004, 37);
        assert.equal(sys.methodCred(91, 2, 7000), 0);
        assert.equal(sys.doorCred(5120), -22);
        assert.equal(sys.beginCall(client, 8192), -14);
        assert.equal(sys.beginCall(client, 4608), -132);
        put(4608, 4800);
        put(4612, 4);
        put(4624, 4864);
        put(4628, 256);
        put(4800, 0x12345678);
        assert.equal(sys.beginCall(client, 4608), 2);
        assert.equal(sys.dispatchCall(8192, 8), -7n);
        sys.abortCall();
        assert.equal(sys.beginCall(client, 4608), 2);
        assert.equal(sys.identity(20), 1n << 32n | 2n);
        const sp = Number(sys.dispatchCall(8192, 1024));
        assert.equal(get(sp), 7);
        assert.equal(get(get(sp + 4)), 0x12345678);
        assert.equal(get(sp + 20), 42);
        assert.equal(sys.doorCred(5120), 0);
        assert.equal(get(5132), 1);
        const cred = 5120 + get(5124);
        assert.deepEqual([get(cred + 24), get(cred + 28), get(cred + 32)], [2, 12, 37]);
        assert.equal(sys.methodCred(92, 0, 0), 0); // server retains its own list
        assert.equal(sys.processInfo(186, 29, 20, 5632, 4), 0);
        assert.equal(get(5632), 0x100);
        const session = ctl(0, 57, 9, 0xc1);
        put(6000, 6100);
        put(6004, 1);
        put(6100, 0x50000);
        put(6104, session);
        put(6200, 0xabcdef);
        assert.equal(sys.replyCall(6200, 257, 6000), -79);
        assert.equal(sys.replyCall(6200, 4, 6000), 0);
        assert.equal(sys.identity(20), 1n);
        assert.equal(sys.endCall(), 0);
        assert.equal(get(get(4608)), 0xabcdef);
        assert.equal(get(4620), 1);
        const received = get(get(4616) + 4);
        assert.equal(ctl(2, received, 6400), 0);
        assert.equal(get(6404), 57);
        assert.equal(sys.beginCall(received, 4608), -48);
        put(4620, 0);
        assert.equal(sys.beginCall(received, 4608), 2);
        assert.equal(ctl(2, session, 6400), -9);
        sys.abortCall();
    }});
});

test('blocking port_getn yields until a peer writes to the watched pipe', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const port = sys.portCall(0x100);
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true);
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        assert.equal(sys.fileCall(42, 4608, 0), 0);
        const a = data.getUint32(512, true), b = data.getUint32(516, true);
        assert.equal(sys.portCall(1, port, 4, a, 1, 73), 0);
        let count, switched;
        const cpu = {ax: () => 182n, pair32: n => count = n,
            switchLwp: (from, to) => switched = [from, to]};
        assert.ok(processCall(cpu, sys, [6, port, 5120, 8, 1, 0]));
        assert.deepEqual(switched, [1, 2]);
        assert.equal(sys.switchLwp(0), 0);
        assert.equal(sys.fileCall(4, b, 4096, 1), 1);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.parkError(), 0);
        assert.equal(count, 1n);
        assert.equal(data.getUint32(1032, true), a);
        assert.equal(data.getUint32(1036, true), 73);
        assert.equal(sys.portCall(6, port, 5120, 8, 1, 0), -11);
    }});
});

test('timed port_getn expires a waiting reader and leaves later events queued', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const port = sys.portCall(0x100);
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true);
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        data.setInt32(516, 1, true);
        assert.equal(sys.waitPort(port, 5120, 8192), -14);
        assert.equal(sys.waitPort(port, 5120, 4608), 2);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.parkError(), 1);
        assert.equal(sys.portCall(3, port, 42, 91), 0);
        assert.equal(sys.portCall(6, port, 5120, 1, 1, 0), 1);
    }});
});

test('a blocked port reader yields to a sender and wakes on data or close', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const port = sys.portCall(0x100);
        assert.equal(sys.waitPort(port, 5120), 0);
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true);
        for (let id = 2; id <= 256; id++)
            assert.equal(sys.createLwp(4096, id === 256 ? 0 : 128, 0), id);
        assert.equal(sys.createLwp(4096, 0, 0), -11);
        assert.equal(sys.waitPort(port, 5120), 256);
        assert.equal(sys.switchLwp(0), 0);
        assert.equal(sys.portCall(3, port, 42, 91), 0);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.parkError(), 0);
        assert.equal(data.getUint32(1024, true), 42);
        assert.equal(data.getUint32(1036, true), 91);
        assert.equal(sys.waitPort(port, 5120), 256);
        assert.equal(sys.fileCall(6, port), 0);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.parkError(), -9);
    }});
});

test('schedctl slots track the running LWP and libc park flag', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true);
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        const first = sys.schedPage(6144);
        assert.equal(first, 6144);
        assert.equal(vm.load8(first), 4);
        assert.equal(sys.park(0), -4);
        vm.store(first + 3, 1);
        assert.equal(sys.park(0), 2);
        const second = sys.schedPage(6144);
        assert.equal(second, first + 16);
        assert.equal(vm.load8(first), 1);
        assert.equal(vm.load8(second), 4);
        assert.equal(sys.unpark(1, 0), 0);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.schedPage(6144), first);
        assert.equal(vm.load8(first), 4);
        assert.equal(vm.load8(second), 2);
    }});
});

test('a sleeping door call can reply while another LWP is using the server', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const put = (addr, value) => data.setUint32(addr - 4096, value, true);
    page.set(new TextEncoder().encode('/etc/svc/volatile/notifications\0'));
    page.set(new TextEncoder().encode('namefs\0'), 128);
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        function peer() {
            assert.equal(sys.context32(0, 6144, 0xdfff0000, 0xe0000000), 0);
            put(6180, 56 * 8 + 3);
            assert.equal(sys.createLwp(6144, 0, 0), 2);
        }
        assert.equal(sys.fork32(0, 0), 2);
        put(4352, sys.doorControl(0, 42, 7, 0xc1));
        assert.equal(file(6, file(5, 4096, 0x502, 0o644)), 0);
        assert.equal(sys.attachDoor(0, 4096, 0x804, 4224, 4352, 4), 0);
        peer();
        assert.equal(sys.switchLwp(2), 2);
        assert.equal(sys.parkServer(), 0);
        peer();
        const fd = file(5, 4096, 0);
        put(4624, 5000);
        put(4628, 4);
        put(4724, 5100);
        put(4728, 4);
        assert.equal(sys.beginCall(fd, 4608), 2);
        assert.equal(sys.park(0, 0, 1), -11);
        assert.equal(sys.deferCall(), 1);
        assert.equal(sys.identity(20), 1n);
        assert.equal(sys.switchLwp(7), 2);
        assert.equal(sys.beginCall(fd, 4708), 2);
        assert.equal(sys.identity(164), 1n);
        assert.equal(sys.unpark(2, 0), 0);
        assert.equal(sys.switchLwp(0), 2);
        put(5200, 77);
        assert.equal(sys.replyCall(5200, 4, 0), 1);
        assert.equal(sys.switchLwp(2), 1);
        put(5200, 99);
        assert.equal(sys.replyCall(5200, 4, 0), 0);
        assert.equal(sys.endCall(), 0);
        assert.equal(data.getUint32(5100 - 4096, true), 99);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(data.getUint32(5000 - 4096, true), 77);
    }});
});

test('the main LWP can join any undetached worker once', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true);
        assert.equal(sys.waitLwp(0, 0), -3);
        assert.equal(sys.fileCall(42, 4672, 0), 0);
        const a = data.getUint32(576, true), b = data.getUint32(580, true);
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        assert.equal(sys.switchLwp(0), 2);
        assert.equal(sys.waitPipe(a, 0, 4704, 4), 1);
        assert.equal(sys.waitLwp(0, 5120), -11); // allow the parent to run
        data.setUint32(604, 42, true);
        assert.equal(sys.fileCall(4, b, 4700, 4), 4);
        assert.equal(sys.waitLwp(0, 5120), 2);
        assert.equal(sys.parkError(), 5);
        assert.equal(data.getUint32(608, true), 42);
        assert.equal(sys.exitLwp(), 1);
        assert.equal(sys.parkError(), 0);
        assert.equal(data.getUint32(1024, true), 2);
        assert.equal(sys.waitLwp(2, 0), -3);
        assert.equal(sys.createLwp(4096, 0, 0), 3);
        assert.equal(sys.switchLwp(0), 3);
        assert.equal(sys.exitLwp(), 1);
        assert.equal(sys.waitLwp(0, 5120), 0);
        assert.equal(data.getUint32(1024, true), 3);
        assert.equal(sys.createLwp(4096, 64, 0), 4);
        assert.equal(sys.waitLwp(0, 0), -3);
    }});
});

test('specific LWP joins handle both exit orders and consume an ID once', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true);
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        assert.equal(sys.waitLwp(2, 5120), 2);
        assert.equal(sys.exitLwp(), 1);
        assert.equal(sys.parkError(), 0);
        assert.equal(data.getUint32(1024, true), 2);
        assert.equal(sys.waitLwp(2, 0), -3);
        assert.equal(sys.createLwp(4096, 0, 0), 3);
        assert.equal(sys.switchLwp(0), 3);
        assert.equal(sys.exitLwp(), 1);
        assert.equal(sys.waitLwp(3, 5120), 0);
        assert.equal(data.getUint32(1024, true), 3);
        assert.equal(sys.waitLwp(3, 0), -3);
        assert.equal(sys.createLwp(4096, 64, 0), 4);
        assert.equal(sys.waitLwp(4, 0), -3);
    }});
});

test('a child draining a full stream makes the last runnable LWP exit retryable', pi, async () => {
    const {vm} = guest(cpu);
    const buf = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    await run({vm, enter(sys) {
        const f = sys.fileCall, sock = sys.socketCall;
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        buf[9] = 56 * 8 + 3;
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        const a = sock(230, 1, 2, 0), b = sock(230, 1, 2, 0);
        buf.set([a, b, 4, 42, 73], 144);
        assert.equal(sock(231, 4672), 0);
        assert.equal(sock(246, a, 0xffff, 0x1001, 4680, 4), 0);
        assert.equal(sock(240, a, 4684, 4, 0x200), 4);
        assert.equal(sock(240, a, 4688, 4, 0x200), -11);
        assert.equal(sys.waitPipe(a, 1, 4688, 4), 2);
        assert.equal(sys.exitLwp(), -11);
        assert.equal(sys.exitDelay(), -1n); // no timer, needs a child
        assert.equal(Number(sys.identity(164)), 2);
        // Read on the child side, then retry the same exit.
        assert.equal(f(3, b, 4692, 4), 4);
        assert.equal(sys.exitLwp(), 1);
        assert.equal(sys.parkError(), 5);
        assert.equal(f(3, b, 4696, 4), 4);
        assert.deepEqual([...buf.slice(149, 151)], [42, 73]);
        assert.equal(f(3, b, 4696, 4), -11);
        assert.equal(sys.waitLwp(2, 0), 0);
        assert.equal(sys.waitLwp(2, 0), -3);
    }});
});

test('detached LWP exit releases its slot, clock and scheduler state', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true);
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        assert.equal(sys.switchLwp(0), 2);
        assert.equal(sys.waitLwp(2, 0), -45);
        assert.equal(sys.continueLwp(2, 1), 0);
        let result;
        const probe = {ax: () => 163n, result32: value => { result = value; }};
        assert.equal(processCall(probe, sys, [2, 0]), true);
        assert.equal(result, 0);
        assert.equal(processCall(probe, sys, [2, 15]), false);
        const addr = sys.schedPage(6144);
        assert.equal(sys.userTime(123n), 123n);
        assert.equal(sys.exitLwp(), 1);
        assert.equal(vm.load8(addr), 0);
        assert.equal(sys.unpark(2, 0), -3);
        assert.equal(sys.lwpRegs(2), 0n);
        assert.equal(processCall(probe, sys, [2, 0]), true);
        assert.equal(result, -3);
        for (let id = 3; id <= 256; id++)
            assert.equal(sys.createLwp(4096, 128, 0), id);
        assert.equal(sys.createLwp(4096, 64, 0), 2);
        assert.equal(sys.switchLwp(0), 2);
        assert.equal(sys.userTime(0n), 0n);
        assert.equal(sys.exitLwp(), 1);
        assert.equal(sys.switchLwp(0), 0);
    }});
});

test('SMF logs leave room for SQLite temporary files and release slots on unlink', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const name = leaf => bytes.set(new TextEncoder().encode('/etc/svc/volatile/' + leaf + '\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        for (let i = 0; i < 256; i++) {
            name('/service-' + i + ':default.log');
            const fd = file(225, 4096, 0x109, 0o644);
            assert.equal(fd, 3);
            assert.equal(file(4, fd, 4096, 16), 16);
            assert.equal(file(6, fd), 0);
        }
        name('sqlite_tmp');
        assert.equal(file(225, 4096, 0x502, 0o600), -28);
        name('service-100:default.log');
        assert.equal(file(10, 4096), 0);
        name('sqlite_tmp');
        const fd = file(225, 4096, 0x502, 0o600);
        assert.equal(fd, 3);
        assert.equal(file(3, fd, 4096, 16), 0);
        assert.equal(file(6, fd), 0);
    }});
});

test('service ID changes and privilege reductions stay in the child', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    await run({vm, enter(sys) {
        function set(n, id) {
            let result;
            const vm = {ax: () => BigInt(n), result32: r => result = r};
            assert.ok(processCall(vm, sys, [id, id]));
            return result;
        }
        const priv = (which, addr) => sys.processInfo(82, 0, 2, which, addr, 16);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(set(23, -1), -22);
        assert.equal(set(46, 65), 0);
        assert.equal(set(202, 15), 0);
        assert.equal(sys.identity(24), (15n << 32n) | 15n);
        assert.equal(sys.identity(47), (65n << 32n) | 65n);
        assert.equal(set(23, 0), -1);
        assert.equal(set(46, 0), -1);
        assert.equal(set(23, 15), 0);
        page.fill(0);
        assert.equal(priv(3, 4096), 0);
        assert.equal(priv(1, 4096), 0);
        page.fill(0xffffffff);
        assert.equal(priv(3, 4096), -1);
        assert.equal(priv(1, 4096), -1);
        assert.equal(sys.processInfo(82, 1, 0, 3, 4096, 16), 0);
        assert.deepEqual([...page.slice(0, 4)], [0, 0, 0, 0]);
        sys.finishChild(0);
        assert.equal(sys.identity(24), 0n);
        assert.equal(sys.identity(47), 0n);
        assert.equal(sys.processInfo(82, 1, 0, 3, 4096, 16), 0);
        assert.ok(page.slice(0, 4).some(Boolean));
    }});
});

test('amd64 service waits in sigsuspend with its door thread available', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'export SMF_FMRI=svc:/system/kbmd:default; /lib/svc/method/kbmd']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    const door = result.attachments.find(e => e.path === '/etc/svc/volatile/kbmd/kbmd_door');
    assert.ok(door && result.servers.includes(door.pid));
});

test('IP management daemon registers its door and serves loopback queries', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'export SMF_FMRI=svc:/network/ip-interface-management:default; ' +
        '/lib/inet/ipmgmtd && ipadm show-if && ipadm show-addr']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.attachments, [{pid: 3, path: '/etc/svc/volatile/ipadm/ipmgmt_door'}]);
    assert.ok(result.doorCalls > 0);
    assert.match(result.output, /lo0\s+IP\s+ok/);
    assert.match(result.output, /127\.0\.0\.1\/8/);
    assert.match(result.output, /::1\/128/);
});

test('root method context checks credentials and isolates fork group updates', pi, async () => {
    const {vm} = guest(cpu);
    const words = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    await run({vm, enter(sys) {
        const call = sys.methodCred;
        assert.equal(call(203, 0, -1), 0);
        assert.equal(call(202, -1, 0), 0);
        assert.equal(call(202, 1, 0), -48);
        assert.equal(call(203, 0, 1), -48);
        words.set([1, 0, -1, 7, 0]); // POP_AND, P_PID, P_MYID, P_ALL
        assert.equal(call(2, 4096, 1, 4128), 0);
        words[8] = 1;
        assert.equal(call(2, 4096, 1, 4128), -48);
        assert.equal(call(2, 4096, 3, 8192), -14);
        words.set([0, 12, 34]);
        assert.equal(call(91, 3, 4096), 0);
        assert.equal(call(91, 65, 4096), -22);
        assert.equal(call(91, 1, 8192), -14);
        assert.equal(call(92, 1, 4096), -22);
        assert.equal(call(70, 2), 0);
        const task = call(70, 1);
        assert.ok(task > 0);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(call(70, 1), task);
        assert.equal(call(70, 0, -1, 0), -22);
        assert.equal(call(70, 0, 1, 0), -48);
        assert.equal(call(70, 0, 0, 1), task + 1);
        assert.equal(call(70, 0, 0, 0), -13);
        assert.equal(call(92, 0), 3);
        assert.equal(call(91, 0, 0), 0);
        assert.equal(call(92, 0), 0);
        sys.finishChild(0);
        assert.equal(call(70, 1), task);
        assert.equal(call(92, 3, 4128), 3);
        assert.deepEqual([...words.slice(8, 11)], [0, 12, 34]);
    }});
});

test('lofi exposes the inner UFS superblock and end of the indexed PI volume', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    const put = (off, text) => bytes.set(new TextEncoder().encode(text + '\0'), off);
    put(0, '/dev/lofictl');
    put(64, '/devices/pseudo/lofi@1:disk');
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        assert.equal(file(5, 4160, 0), -2);
        const ctl = file(5, 4096, 0x402);
        assert.equal(ctl, 3);
        const map = ptr => file(54, ctl, 0x4c4601, ptr);
        assert.equal(map(8192), -14);
        assert.equal(map(4352), -48);
        put(256 + 20, '/usr.lgz');
        assert.equal(map(4352), 1);
        assert.equal(data.getUint32(256, true), 1);
        data.setUint32(256, 0, true);
        assert.equal(map(4352), -16);
        assert.equal(file(6, ctl), 0);
        assert.equal(file(5, 4160, 2), -30);
        const fd = file(5, 4160, 0);
        assert.equal(fd, 3);
        assert.equal(sys.seek(fd, 8192n, 0), 8192);
        assert.equal(file(3, fd, 4352, 2048), 2048);
        assert.equal(data.getUint32(256 + 1372, true), 0x11954);
        assert.equal(sys.seek(fd, 131071n, 0), 131071);
        assert.equal(file(3, fd, 4352, 2), 2);
        assert.equal(file(217, fd, 4352), 0); // fstat64
        const length = data.getBigUint64(256 + 52, true);
        assert.ok(length > 131072n);
        assert.equal(sys.seek(fd, -64n, 2), Number(length - 64n));
        assert.equal(file(3, fd, 4352, 128), 64);
        assert.equal(file(3, fd, 4352, 1), 0);
        assert.equal(file(6, fd), 0);
    }});
});

test('read-only /usr mount switches UFS devices and preserves root descriptors', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    const put = (offset, path) => bytes.set(new TextEncoder().encode(path + '\0'), offset);
    put(0, '/dev/lofictl');
    put(32, '/devices/pseudo/lofi@1:disk');
    put(64, '/usr');
    put(80, 'ufs');
    put(96, '/usr/bin/i86/ksh93');
    put(128, '/usr/../sbin/init');
    put(160, '/usr/sbin/devfsadm');
    put(256 + 20, '/usr.lgz');
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        const mount = flags => sys.mountUfs(4128, 4160, flags, 4176);
        assert.equal(mount(0x105), -5);
        const ctl = file(5, 4096, 2);
        assert.equal(file(54, ctl, 0x4c4601, 4352), 1);
        const shell = file(5, 4192, 0);
        assert.ok(shell > ctl);
        assert.equal(mount(0x104), -48);
        assert.equal(mount(0x105), 0);
        assert.equal(mount(0x105), -16);
        for (const [addr, dev] of [[4256, 8], [4224, 1], [4160, 8]]) {
            assert.equal(file(215, addr, 4352), 0);
            assert.equal(view.getUint32(256, true), dev);
        }
        for (const fd of [shell, file(5, 4256, 0)]) {
            assert.equal(file(3, fd, 4352, 4), 4);
            assert.deepEqual([...bytes.slice(256, 260)], [127, 69, 76, 70]);
        }
        const dir = file(5, 4160, 0);
        assert.ok(file(213, dir, 4352, 2048) > 0);
    }});
});

test('repeated /usr metadata queries preserve symlinks and the mount boundary', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const view = new DataView(page.buffer, page.byteOffset, page.length);
    await run({vm, enter(sys) {
        assert.equal(sys.shellUsr(), 0);
        const inspect = (path, follow) => {
            page.set(new TextEncoder().encode(path + '\0'));
            assert.equal(sys.fileCall(follow ? 215 : 216, 4096, 4352), 0);
            return [view.getUint32(256, true), view.getUint32(280, true) & 0xf000];
        };
        for (let i = 0; i < 3; i++) {
            assert.deepEqual(inspect('/usr/bin/sh', false), [8, 0xa000]);
            assert.deepEqual(inspect('/usr/bin/sh', true), [8, 0x8000]);
            assert.deepEqual(inspect('/usr/../sbin/init', true), [1, 0x8000]);
            assert.deepEqual(inspect('/usr/bin/i86/ksh93', false), [8, 0x8000]);
            assert.deepEqual(inspect('/usr/bin/i86/ksh93', true), [8, 0x8000]);
        }
    }});
});

test('waitid(P_ALL) cannot starve an earlier exit behind fresh foreground helpers', pi, async () => {
    const {vm} = guest(cpu);
    const view = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        for (const id of [2, 3]) {
            assert.equal(sys.fork32(0, 0), id);
            assert.equal(sys.processInfo(37, 1, 1), -1); // PID 1 is protected
            sys.finishChild(1);
        }
        assert.equal(sys.wait32(7, 0, 4096, 129), 0); // WNOWAIT
        assert.equal(view.getUint32(12, true), 2);
        assert.equal(sys.processInfo(37, 2, 0), 0);
        assert.equal(sys.wait32(7, 0, 4096, 1), 0);
        assert.equal(view.getUint32(12, true), 2);
        assert.equal(sys.processInfo(37, 2, 0), -3); // kill -0
        assert.equal(sys.wait32(7, 0, 4096, 1), 0);
        assert.equal(view.getUint32(12, true), 3);
    }});
});

test('waitid can collect completed siblings by PID out of order', pi, async () => {
    const {vm} = guest(cpu);
    const view = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        for (const id of [2, 3, 4]) {
            assert.equal(sys.fork32(0, 0), id);
            sys.finishChild(id + 10);
        }
        assert.equal(sys.processInfo(37, 2, 0), 0);
        for (const id of [3, 2, 4]) {
            assert.equal(sys.wait32(0, id, 4096, 129), 0);
            assert.equal(view.getUint32(12, true), id);
            assert.equal(sys.wait32(0, id, 4096, 1), 0);
            assert.equal(sys.wait32(0, id, 4096, 1), -10);
        }
        assert.equal(sys.wait32(7, 0, 4096, 1), -10);
    }});
});

test('stock root method mounts compressed /usr and runs its ISA pipeline', pi, async () => {
    const {result} = await run(guest(cpu, undefined,
        ['/sbin/sh', '-c', 'exec /lib/svc/method/fs-root']));
    assert.equal(result.exitCode, 0);
    for (const name of ['/usr/sbin/lofiadm', '/usr/sbin/devfsadm', '/usr/bin/isainfo', '/usr/bin/awk']) {
        const entry = result.execs.find(e => e.name === name);
        assert.ok(entry, name);
        assert.ok(result.children.some(c => c.pid === entry.pid && c.code === 0), name);
    }
    assert.ok(result.queries.some(q => q.cmd === 517 && q.result === 6));
    assert.ok(result.queries.some(q => q.cmd === 516 && q.result === 5));
    assert.match(result.output, /device policy load failed/);
});

test('private file mappings preserve offsets and restrict permissions and bounds', pi, async () => {
    const size = (await archiveFile('/sbin/init')).length;
    const runtime = guest(cpu);
    const {vm} = runtime;
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    page.set(new TextEncoder().encode('/sbin/init\0'));
    runtime.enter = sys => {
        assert.equal(sys.initArenas(), 1);
        const fd = sys.fileCall(5, 4096, 0);
        const map = (len, off, prot = 1) => sys.mapFile(0, len, prot, 2, fd, off);
        assert.equal(map(64, 1), -22);
        assert.equal(map(64, 0, 3), -48);
        assert.equal(sys.mapFile(0, 64, 3, 1, fd, 0), -48);
        assert.equal(sys.mapFile(0, 64, 1, 3, fd, 0), -48);
        assert.equal(map(size + 1, 0), -22);
        assert.equal(sys.seek(fd, 4096n, 0), 4096);
        const base = map(size - 4096, 4096);
        assert.equal(base, 0x40000000);
        assert.equal(sys.seek(fd, 0n, 1), 4096);
        assert.equal(sys.fileCall(3, fd, 4096, 256), 256);
        assert.equal(sys.fileCall(6, fd), 0);
        for (let i = 0; i < 256; i++) assert.equal(vm.load8(base + i), page[i]);
        assert.equal(vm.load8(base + size - 4096), 0);
        assert.equal(vm.store(base, 42), -1);
        assert.equal(vm.unmap32(base, size - 4096), 0);
        sys.release(base, size - 4096);
    };
    await run(runtime);
});

test('diagnostic shell gets a fresh terminal and sees the original volatile files', pi, async () => {
    const path = '/etc/svc/volatile/console-test';
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c', 'print original; print kept >' + path]);
    const lines = ['print $$', 'cat ' + path, 'exit 7'];
    runtime.diagnostics = boot => {
        assert.equal(boot.exitCode, 0);
        return () => lines.shift() ?? null;
    };
    const {result} = await run(runtime);
    assert.equal(result.output, 'original\n');
    assert.equal(result.shell.pid, 2);
    assert.equal(result.shell.exitCode, 7);
    assert.match(result.shell.output, /print \$\$\n2\n/);
    assert.match(result.shell.output, /\nkept\n/);
    assert.doesNotMatch(result.shell.output, /original/);
});

test('datalink bootstrap creates the management door and parks the daemon', pi, async () => {
    const {result} = await run(guest(cpu, undefined, ['/sbin/sh', '-c',
        'export SMF_FMRI=svc:/network/datalink-management:default; /sbin/dlmgmtd']));
    assert.equal(result.exitCode, 0);
    assert.deepEqual(result.servers, [3]);
    assert.deepEqual(result.attachments, [{pid: 3, path: '/etc/svc/volatile/dladm/dlmgmt_door'}]);
});

test('global zone, datalink control and volatile service directory bounds', pi, async () => {
    const {vm} = guest(cpu);
    const words = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    const put = path => new Uint8Array(words.buffer, words.byteOffset + 512, 1024)
        .set(new TextEncoder().encode(path + '\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        words.set([0, 42]);
        assert.equal(sys.processInfo(227, 4, 4100, 4096), 0);
        assert.deepEqual([...words.slice(0, 2)], [1, 42]);
        assert.equal(sys.processInfo(227, 4, 4100, 4096), 0);
        assert.equal(words[1], 0);
        assert.equal(sys.processInfo(227, 2, 0, 3, 4100, 4), 4);
        assert.equal(words[1], 4);
        put('/dev/dld');
        const fd = file(5, 4608, 2);
        assert.equal(fd, 3);
        assert.equal(file(54, fd, 0xd1d0010, 4096), -2);
        assert.equal(file(54, fd, 0xd1d0010, 8192), -14);
        assert.equal(file(54, fd, 0, 4096), -48);
        assert.equal(file(4, fd, 4096, 1), -6);
        put('/etc/svc/volatile/dladm');
        assert.equal(file(80, 4608, 0o755), 0);
        assert.equal(file(80, 4608, 0o755), -17);
        assert.equal(file(15, 4608, 0o750), 0);
        assert.equal(file(16, 4608, 15, 65), 0);
        assert.equal(file(215, 4608, 4096), 0);
        assert.deepEqual([...words.slice(6, 10)], [0o40750, 1, 15, 65]);
        assert.equal(file(10, 4608), -21);
        put('/etc/svc/volatile/dladm/../test');
        assert.equal(file(5, 4608, 0x102, 0o600), -30);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(sys.methodCred(136, 65), 0);
        assert.equal(sys.methodCred(141, 15), 0);
        assert.equal(sys.identity(24), 15n << 32n);
        assert.equal(sys.identity(47), 65n << 32n);
        assert.equal(sys.methodCred(141, 0), -1);
        assert.equal(sys.processInfo(82, 0, 2, 0, 4096, 16), 0);
        assert.equal(sys.processInfo(82, 1, 0, 0, 4200, 16), 0);
        assert.deepEqual(words.slice(26, 30), words.slice(0, 4));
        sys.finishChild(0);
        assert.equal(sys.identity(24), 0n);
    }});
});

test('close_range bounds, holes and flags are local to the process', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    page.set(new TextEncoder().encode('/dev/null\0'));
    await run({vm, enter(sys) {
        const f = sys.fileCall;
        for (let fd = 3; fd <= 6; fd++) assert.equal(f(5, 4096, 0), fd);
        assert.equal(f(41, 4, 3, 0), -22);
        assert.equal(f(41, 3, -1, 4), -22);
        assert.equal(f(41, 3, 4, 1), 0);
        assert.equal(f(41, 4, 4, 2), 0);
        assert.equal(f(62, 4, 1), 3);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(f(62, 4, 1), -9);
        assert.equal(f(62, 3, 1), 1);
        sys.finishChild(0);
        assert.equal(f(62, 4, 1), 3);
        assert.equal(f(6, 5), 0);
        assert.equal(f(41, 3, -1, 0), 0);
        assert.equal(f(62, 2, 1), 0);
        for (let fd = 3; fd <= 6; fd++) assert.equal(f(62, fd, 1), -9);
        assert.equal(f(41, -1, -1, 0), 0);
    }});
});

test('bootadm reads the kernel header through a shared read-only mmap64', pi, async () => {
    let mapped = false, unmapped = false;
    const {result} = await run(guest(cpu, (_, call, args, vm) => {
        if (call === 214) {
            assert.deepEqual(args.slice(0, 4), [0, 8192, 1, 1]);
            assert.equal(vm.arg32(6), 0n);
            mapped = true;
        }
        if (mapped && call === 117 && args[1] === 8192) {
            assert.equal(vm.load8(args[0]), 0x7f);
            assert.equal(vm.load8(args[0] + 4), 2); // ELFCLASS64
            unmapped = true;
        }
    }, ['/sbin/bootadm', 'update-archive', '-vnC']));
    assert.ok(mapped && unmapped);
    assert.equal(result.exitCode, 1);
    assert.match(result.output, /create_ramdisk/);
});

test('futimens retains omitted times, validates both and rejects immutable files', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Int32Array(page.buffer, page.byteOffset, 1024);
    await run({vm, enter(sys) {
        const f = sys.fileCall;
        page.set(new TextEncoder().encode('/etc/svc/volatile/marker\0'));
        const fd = f(5, 4096, 0x101, 0o600);
        const set = (...values) => {
            words.set(values);
            return f(110, 0, fd, 4096);
        };
        const times = () => {
            assert.equal(f(217, fd, 4096), 0);
            return [...words.slice(15, 19)];
        };
        assert.equal(set(100, 1, 200, 2), 0);
        assert.deepEqual(times(), [100, 1, 200, 2]);
        assert.equal(set(300, 3, 400, 1e9), -22);
        assert.deepEqual(times(), [100, 1, 200, 2]);
        assert.equal(set(300, 3, 0, -2), 0);
        assert.deepEqual(times(), [300, 3, 200, 2]);
        assert.equal(f(110, 0, fd, 0), 0);
        assert.ok(times()[2] > 200);
        assert.equal(f(110, 0, fd, 8192), -14);
        page.set(new TextEncoder().encode('/etc/release\0'));
        assert.equal(f(110, 0, f(5, 4096, 0), 0), -30);
    }});
});

test('working directories survive fork and resolve relative programs and files', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const put = path => page.set(new TextEncoder().encode(path + '\0'));
    await run({vm, enter(sys) {
        put('/etc');
        assert.equal(sys.fileCall(12, 4096), 0);
        assert.equal(sys.fork32(0, 0), 2);
        put('../sbin');
        assert.equal(sys.fileCall(12, 4096), 0);
        put('init');
        assert.equal(sys.fileCall(5, 4096, 0), 3);
        sys.finishChild(0);
        assert.equal(sys.processInfo(229, 4096, 4), -34);
        assert.equal(sys.processInfo(229, 4096, 5), 0);
        assert.equal(new TextDecoder().decode(page.slice(0, 5)), '/etc\0');
        put('release');
        assert.equal(sys.fileCall(5, 4096, 0), 3);
        put('x'.repeat(1020));
        assert.equal(sys.fileCall(5, 4096, 0), -78);
    }});
    const {result} = await run(guest(cpu, undefined, ['/sbin/sh', '-c',
        'cd /etc; pwd; ls sock2path.d; cd ../sbin; ./uname -s']));
    assert.equal(result.exitCode, 0);
    assert.match(result.output, /^\/etc\n.*driver%2Fnetwork%2Fbpf.*\nSunOS\n$/s);
});

test('pathconf and read-only ACLs expose mode bits for long listings', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const put = path => page.set(new TextEncoder().encode(path + '\0'));
    await run({vm, enter({fileCall: f}) {
        put('/missing');
        assert.equal(f(113, 4096, 20), -2);
        put('/etc/release');
        assert.equal(f(113, 4096, 20), 1);
        assert.equal(f(113, 4096, 9999), -22);
        assert.equal(f(118, 99, 20), -9);
        assert.equal(f(185, 4096, 3), 4);
        assert.equal(f(185, 4096, 1, 2, 5120), -22);
        assert.equal(f(185, 4096, 1, 3, 5120), -28);
        assert.equal(f(185, 4096, 1, 4, 8192), -14);
        assert.equal(f(185, 4096, 1, 4, 5120), 4);
        const entries = new DataView(page.buffer, page.byteOffset + 1024, 48);
        assert.deepEqual([0, 12, 24, 36].map(i =>
            [entries.getInt32(i, true), entries.getUint16(i+8, true)]),
            [[1, 6], [4, 4], [16, 7], [32, 4]]);
        const fd = f(5, 4096, 0);
        assert.equal(f(118, fd, 20), 1);
        assert.equal(f(200, fd, 3), 4);
        assert.equal(f(90, 4096, 5120, 3), -22);
        put('/bin');
        page[1027] = 255;
        assert.equal(f(90, 4096, 5120, 3), 3);
        assert.deepEqual([...page.slice(1024, 1028)], [117, 115, 114, 255]);
    }});
    const {result} = await run(guest(cpu, undefined, ['/sbin/sh', '-c',
        'ls -l && uname -s']));
    assert.equal(result.exitCode, 0);
    assert.match(result.output, /^lrwxrwxrwx\s+1\s+root\s+root\s+7 .* bin -> usr\/bin$/m);
    assert.match(result.output, /\nSunOS\n$/);
});

test('standalone shell mounts /usr for real guest text utilities', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'print $PATH; grep SmartOS /etc/release; /usr/bin/awk \'BEGIN {print 12 * 7}\'']);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(runtime.usrStatus, 0);
    assert.equal(result.exitCode, 0);
    assert.match(result.output, /^\/sbin:\/usr\/bin:\/usr\/sbin\n.*SmartOS .*\n84\n$/);
    assert.ok(result.execs.some(e => e.name === '/usr/bin/grep'));
});

test('poll validates standard descriptors together even with no requested events', pi, async () => {
    const {vm} = guest(cpu);
    const list = new Int32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 6);
    await run({vm, enter({fileCall, pollFiles}) {
        // Each little-endian pollfd contains an int fd and two short masks.
        list.set([0, -65536, 1, -65536, 2, -65536]);
        assert.equal(pollFiles(4096, 3, 1), 0);
        assert.deepEqual([...list], [0, 0, 1, 0, 2, 0]);
        list[1] = 1;
        list[3] = 4;
        assert.equal(pollFiles(4096, 3, 1), 1);
        assert.deepEqual([...list], [0, 1, 1, 4 | (4 << 16), 2, 0]);
        assert.equal(fileCall(6, 2), 0);
        list[3] = 0;
        assert.equal(pollFiles(4096, 3, 1), 1);
        assert.equal(list[5], 0x20 << 16); // POLLNVAL
        assert.equal(pollFiles(4096, 1, 0), -11); // wait for console input
    }});
});

test('guest random devices support nonblocking reads, dup and poll', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter({fileCall: f, pollFiles}) {
        for (const path of ['/dev/urandom', '/dev/random']) {
            page.set(new TextEncoder().encode(path + '\0'));
            assert.equal(f(5, 4096, 1), -13);
            const fd = f(5, 4096, 0x880);
            assert.ok(fd >= 3);
            const other = f(62, fd, 0, 0);
            assert.ok(other > fd);
            assert.equal(f(6, fd), 0);
            const view = new DataView(page.buffer, page.byteOffset);
            view.setInt32(128, other, true);
            view.setInt16(132, 1, true);
            assert.equal(pollFiles(4224, 1, 0), 1);
            assert.equal(view.getInt16(134, true), 1);
            assert.equal(f(3, other, 8192, 1), -14);
            assert.equal(f(3, other, 5120, 64), 64);
            assert.notDeepEqual(page.slice(1024,1056), page.slice(1056,1088));
            assert.equal(f(6, other), 0);
        }
    }});
});

test('amd64 exec loads its native linker and zfs queries the empty pool namespace', pi, async () => {
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c',
        "isainfo -b; isalist; /usr/sbin/zfs list -H -p -o name zones/test; print status=$?; uname -s"]);
    shell.mountUsr = true;
    const {result} = await run(shell, 128);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /^64\namd64 i386\n/);
    assert.ok(result.objects.some(path => path?.endsWith('/64/libc.so.1')));
    assert.match(result.output, /cannot open 'zones\/test': dataset does not exist/);
    assert.match(result.output, /status=1\nSunOS\n/);
    assert.equal(result.exitCode, 0);
});

test('guest exec can run both standard shell paths with -c and arguments', pi, async () => {
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c',
        `/bin/sh -c 'print "$0 $1"' first 42 && /usr/bin/sh -c 'print "$0 $1"' second 73`]);
    shell.mountUsr = true;
    const {result} = await run(shell, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.equal(result.output, 'first 42\nsecond 73\n');
});

test('large guest Node executable and script arguments pass through the PI loader', pi, async () => {
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c', '/usr/node/bin/node --version && dmesg']);
    shell.mountUsr = true;
    const {result} = await run(shell, 128);
    assert.equal(result.exitCode, 0);
    assert.match(result.output, /^v0\.10\.\d+\n/);
    assert.deepEqual(result.execs.find(e => e.name === '/usr/bin/dmesg')?.argv,
        ['/usr/bin/sh', '/usr/bin/dmesg']);
    assert.ok(result.execs.some(e => e.name === '/usr/bin/date'));
});

test('legacy uname returns fixed width fields and checks the full destination', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        page.fill(255);
        assert.equal(sys.oldUname(4096), 1);
        const fields = ['SunOS', 'unkernel', '5.11', 'wasm64', 'i86pc'];
        assert.equal(new TextDecoder().decode(page.subarray(0, 45)),
            fields.map(field => field.padEnd(9, '\0')).join(''));
        assert.equal(page[45], 255);
        assert.equal(sys.oldUname(8192 - 44), -14);
    }});
});

test('stock imgadm starts through its Node interpreter', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c', 'imgadm --version']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.match(result.output, /^imgadm \d+\.\d+\.\d+\s*$/);
});

test('guest Node receives SIGCLD while waiting for command output on its port', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        `/usr/node/bin/node -e 'require("child_process").exec("print hello",function(err,s){process.exit(!err && s.trim()==="hello" ? 42 : 1)})'`]);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 42, result.output);
});

test('stock guest Node initializes V8 and executes JavaScript', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        '/usr/node/bin/node -e "process.exit(6*7)"']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 42, result.output);
});

test('positioned writes use the full offset and never advance the descriptor', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter({fileCall: f, seek}) {
        page.set(new TextEncoder().encode('/etc/svc/volatile/state\0'));
        const fd = f(225, 4096, 0x502, 0o600);
        assert.ok(fd >= 3);
        assert.equal(f(174, fd, 4096, 2, 1), 2);
        assert.equal(f(223, fd, 4097, 2, 3, 0), 2);
        assert.equal(f(223, fd, 4096, 1, 0, 1), -27);
        assert.equal(f(174, fd, 4096, 1, -1), -22);
        assert.equal(f(223, fd, 4096, 1, 0, -1), -22);
        assert.equal(seek(fd, 0n, 1), 0);
        assert.equal(f(3, fd, 5120, 5), 5);
        assert.deepEqual([...page.slice(1024, 1029)], [0, 47, 101, 101, 116]);
        assert.equal(f(6, fd), 0);
        assert.equal(f(223, f(225, 4096, 0), 4096, 1, 0, 0), -9);
    }});
});

test('positioned reads preserve shared offsets and retain the high word of pread64', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter({fileCall: f, seek}) {
        page.set(new TextEncoder().encode('/sbin/ifconfig\0'));
        const fd = f(5, 4096, 0);
        assert.ok(fd >= 3);
        assert.equal(seek(fd, 8n, 0), 8);
        assert.equal(f(173, fd, 5120, 4, 1), 4);
        assert.deepEqual([...page.slice(1024, 1028)], [69, 76, 70, 1]);
        assert.equal(f(173, fd, 5120, 4, -1), -22);
        assert.equal(f(222, fd, 5120, 4, 1, 1), 0);
        assert.equal(f(222, fd, 5120, 4, 1, -1), -22);
        assert.equal(f(222, fd, 8192, 4, 0, 0), -14);
        assert.equal(f(222, fd, 5120, 4, 0, 0), 4);
        assert.equal(page[1024], 127);
        assert.equal(seek(fd, 0n, 1), 8);
    }});
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c',
        'file /sbin/ifconfig /etc/release']);
    shell.mountUsr = true;
    const {result} = await run(shell);
    assert.equal(result.exitCode, 0);
    assert.match(result.output, /ELF 32-bit/);
    assert.match(result.output, /ascii text/i);
});

test('CPU shares persist across guest processes and require resource privilege', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const view = new DataView(page.buffer, page.byteOffset, page.length);
    page.set(new TextEncoder().encode('zone.cpu-shares\0'));
    page.set(new TextEncoder().encode('global\0'), 64);
    await run({vm, enter(sys) {
        const ctl = sys.resourceControl;
        assert.equal(sys.processInfo(227, 6, 4160), 0);
        assert.equal(sys.processInfo(227, 6, 4096), -22);
        assert.equal(sys.processInfo(227, 6, 8192), -14);
        assert.equal(ctl(2, 0, 0, 0, 0), 16);
        assert.equal(ctl(2, 0, 8192, 0, 16), -14);
        assert.equal(ctl(0, 4160, 0, 4352), -22);
        assert.equal(ctl(0, 4096, 0, 4352), 0);
        assert.equal(view.getBigUint64(256, true), 1n);
        assert.equal(ctl(0, 4096, 4352, 4608, 0, 1), 0);
        assert.equal(view.getBigUint64(512, true), 65535n);
        assert.equal(ctl(0, 4096, 4608, 4608, 0, 1), -2);
        const replace = () => ctl(1, 4096, 4352, 4608, 0, 2);
        assert.equal(replace(), -22);
        page.copyWithin(512, 256, 304);
        view.setBigUint64(512, 65536n, true);
        assert.equal(replace(), -22);
        view.setBigUint64(512, 256n, true);
        assert.equal(sys.fork32(0, 0), 2);
        assert.equal(replace(), 0);
        sys.finishChild(0);
        assert.equal(replace(), -2);
        assert.equal(ctl(0, 4096, 0, 4352, 0, 2), 0);
        assert.equal(view.getBigUint64(256, true), 256n);
        assert.equal(sys.methodCred(141, 15), 0);
        assert.equal(replace(), -13);
    }});
});

test('stock rctladm walks the configured zone controls and saves a volatile file', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'rctladm && cat /etc/rctladm.conf']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /^zone\.cpu-shares\s+syslog=n\/a/m);
    assert.match(result.output, /^zone\.cpu-shares=none$/m);
});

test('tmpfs boot mounts reject unsupported options, duplicate mounts and cross-device moves', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Uint32Array(page.buffer, page.byteOffset);
    for (const [i, text] of ['swap', '/tmp', '/var/run', 'tmpfs', '/tmp/file',
        '/var/run/file', '/etc/mnttab', '/etc', 'size=10m', '/tmp/'].entries()) {
        page.set(new TextEncoder().encode(text + '\0'), 32 * i);
    }
    await run({vm, enter({fileCall: f, methodCred, mountUfs}) {
        const mount = (dir, options = 5000) => mountUfs(4096, dir, 384, 4192, 0, 0, options);
        assert.equal(mount(4128, 4352), -48);
        assert.equal(mount(4128, 8192), -14);
        assert.equal(mount(4320), -48);
        assert.equal(mount(4128), 0);
        assert.equal(mount(4128), -16);
        assert.equal(f(79, 4128), -16);
        assert.equal(f(6, f(5, 4224, 0x502, 0o600)), 0);
        assert.equal(f(5, 4256, 0x502, 0o600), -30);
        assert.equal(mount(4160), 0);
        assert.equal(f(134, 4224, 4256), -18);
        assert.equal(f(6, f(5, 4256, 0x502, 0o600)), 0);
        assert.equal(f(217, f(5, 4384, 0), 4608), 0);
        assert.equal(words[128], 13);
        assert.equal(words[134] & 0o7777, 0o1777);
        const fd = f(5, 4288, 0);
        assert.equal(f(54, fd, 0x6d01, 4608), 0);
        assert.equal(words[128], 3);
        assert.equal(methodCred(141, 15), 0);
        assert.equal(mount(4160), -1);
        assert.equal(f(5, 4256, 2), -13);
    }});
});

test('stock fs-minimal mounts both RAM trees and retains the timezone sync file', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'export SMF_FMRI=svc:/system/filesystem/minimal:default; ' +
        '/lib/svc/method/fs-minimal && test -f /var/run/tzsync && ' +
        'echo ready >/var/run/status && cat /var/run/status && ' +
        'cat /etc/mnttab && df -k /tmp /var/run']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0, result.output);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /^ready\n/);
    for (const path of ['/tmp', '/var/run']) {
        assert.ok(result.output.includes('swap\t' + path + '\ttmpfs\trw\t0\n'));
        assert.match(result.output, new RegExp('^swap\\s+\\d+.*\\s' + path + '$', 'm'));
    }
});

test('mnttab reports active UFS volumes and retries short buffers without skipping rows', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const words = new Uint32Array(page.buffer, page.byteOffset);
    await run({vm, enter({fileCall: f, shellUsr, seek}) {
        page.set(new TextEncoder().encode('/etc/mnttab\0'));
        const fd = f(5, 4096, 0);
        assert.ok(fd >= 3);
        assert.equal(f(54, fd, 0x6d01, 4128), 0);
        assert.equal(words[8], 1);
        words.set([4224, 1, 4352], 8);
        const next = () => f(54, fd, 0x6d08, 4128);
        assert.equal(next(), 2);
        words[9] = 256;
        assert.equal(next(), 0);
        assert.equal(words[38], 1);
        assert.equal(next(), 1);
        assert.equal(shellUsr(), 0);
        assert.equal(seek(fd, 0n, 0), 0);
        assert.equal(next(), 0);
        assert.equal(next(), 0);
        assert.equal(words[38], 8);
        assert.equal(next(), 1);
        assert.equal(seek(fd, 0n, 0), 0);
        const n = f(3, fd, 4352, 256);
        assert.match(new TextDecoder().decode(page.slice(256, 256+n)),
            /^boot_archive\t\/\tufs\tro\t0\n.*\t\/usr\tufs\tro\t0\n$/);
    }});
});

test('df lists both boot devices with read-only capacity', pi, async () => {
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c', 'df -k / /usr']);
    shell.mountUsr = true;
    const {result} = await run(shell);
    assert.equal(result.exitCode, 0);
    assert.match(result.output, /boot_archive\s+\d+\s+\d+\s+0\s+100%\s+\/\n/);
    assert.match(result.output, /lofi@1:disk\s+\d+\s+\d+\s+0\s+100%\s+\/usr\n/);
});

test('find walks the mounted archive and follows a symlink only with -L', pi, async () => {
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c',
        'find /etc -name release && find /bin -type l && find -L /bin -type d -prune']);
    shell.mountUsr = true;
    const {result} = await run(shell);
    assert.equal(result.exitCode, 0);
    assert.equal(result.output, '/etc/release\n/bin\n/bin\n');
});

test('sysconfig and processor queries reflect the boot heap and CPU', pi, async () => {
    for (const mib of [16, 128]) {
        const {vm} = guest(cpu);
        const ptr = Number(vm.map(4096n, 6));
        await run({vm, enter(sys) {
            assert.equal(sys.config(26), mib * 1048576 / sys.config(6));
            assert.equal(sys.config(44), 1); // maximum CPU count
            assert.equal(sys.config(45), 0); // maximum ID
            assert.equal(sys.config(11), 1);
            assert.equal(sys.config(12), 1);
            assert.equal(sys.processInfo(189, 0, 3), 2); // P_STATUS -> P_ONLINE
            assert.equal(sys.processInfo(189, 1, 3), -22);
            assert.equal(sys.processInfo(189, -1, 3), -22);
            assert.equal(sys.processInfo(189, 0, 1), -48); // no offlining
            assert.equal(sys.processInfo(188, 0, 8192), -14);
            assert.equal(sys.processInfo(188, 0, 4096), 0);
            assert.equal(new DataView(vm.memory.buffer).getInt32(ptr, true), 2);
        }}, mib);
    }
});

test('processor set queries report the live default CPU partition', pi, async () => {
    const {vm} = guest(cpu);
    const data = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const pset = (...args) => sys.processInfo(207, ...args);
        const type = 4096, count = 4100, list = 4104;
        data.setUint32(8, 42, true);
        assert.equal(pset(3, -3, type, count, list), 0); // PS_MYID, zero capacity
        assert.equal(data.getInt32(0, true), -1); // PS_NONE
        assert.equal(data.getUint32(4, true), sys.config(11));
        assert.equal(data.getUint32(8, true), 42);
        assert.equal(pset(3, -1, 0, count, list), 0);
        assert.equal(data.getUint32(8, true), 0);
        assert.equal(pset(3, 0, type, count, list), -22);
        assert.equal(pset(3, -3, 0, count, 8192), -14);
        assert.equal(pset(3, -3, 0, 8192, 0), -14);
        assert.equal(pset(6, list, count), 0);
        assert.equal(data.getUint32(4, true), 0); // no private sets
        assert.equal(pset(6, list, 8192), -14);
        assert.equal(pset(0, type), -48); // no private set creation
    }});
});

test('stock psrinfo and getconf see the same online processor', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'psrset -i && getconf NPROCESSORS_MAX && psrinfo -s 0 && psrinfo -v']);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /^1\n1\nStatus of virtual processor 0/);
    assert.match(result.output, /on-line since/);
    assert.doesNotMatch(result.output, /1970/);
});

test('stock disk and statistics tools leave the sysconfig retry loops', pi, async () => {
    const lines = ['iostat', 'vmstat', 'zdb -l /dev/rdsk/c0t0d0', 'print resumed', 'exit 0'];
    let pages = 0, ids = 0, status = 0;
    const trace = (event, call, args) => {
        if (event !== 256) return;
        if (call === 137 && args[0] === 26) pages++;
        if (call === 137 && args[0] === 45) ids++;
        if (call === 189) status++;
        assert.ok(pages + ids + status < 32, 'repeated resource probe');
    };
    const runtime = guest(cpu, trace, ['/sbin/sh', '-i', '-p'], () => lines.shift());
    runtime.mountUsr = true;
    runtime.disk = {
        size: 2 ** 32,
        async read(off, [bytes]) { bytes.fill(0); },
        async write() { assert.fail('unexpected disk write'); },
        async flush() {}
    };
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0);
    assert.ok(pages >= 1 && ids >= 2 && status >= 2);
    assert.match(result.output, /\nresumed\n/);
});

test('read-only i386 kstat chain reports heap pages, zone and CPU state', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(bytes.buffer, bytes.byteOffset);
    const get = offset => data.getUint32(offset, true);
    const put = (offset, value) => data.setUint32(offset, value, true);
    const string = offset => new TextDecoder().decode(bytes.subarray(offset, bytes.indexOf(0, offset)));
    await run({vm, enter({fileCall: file}) {
        bytes.set(new TextEncoder().encode('/dev/kstat\0'));
        assert.equal(file(5, 4096, 1), -13);
        const fd = file(5, 4096, 0);
        assert.ok(fd >= 3);
        assert.equal(file(3, fd, 4096, 1), -6);
        assert.equal(file(54, fd, 0x4b01), 1);
        assert.equal(file(54, fd, 0x4b03, 4096), -13);
        const read = () => file(54, fd, 0x4b02, 4096);
        bytes.fill(0);
        assert.equal(read(), -12);
        assert.equal(get(120), 5);
        assert.equal(get(124), 5 * 152);
        assert.ok(bytes[115] & 2);
        put(116, 5120);
        assert.equal(read(), 1);
        assert.equal(string(1024 + 152 + 52), 'system_pages');
        assert.equal(string(1024 + 304 + 84), 'zone_misc');
        put(12, 1);
        assert.equal(read(), 1);
        assert.equal(string(1024), 'physmem');
        assert.equal(get(1056), 4096);
        put(12, 2);
        assert.equal(read(), -12);
        assert.equal(read(), 1);
        assert.equal(string(1024), 'zonename');
        assert.equal(string(get(1056) - 4096), 'global');
        put(116, 8192);
        assert.equal(read(), -14);
        put(12, 3);
        put(116, 5120);
        assert.equal(read(), -12);
        assert.equal(read(), 1);
        assert.equal(string(1024), 'state');
        assert.equal(string(1056), 'on-line');
        assert.equal(string(1072), 'state_begin');
        assert.ok(get(1104) > 0);
        put(12, 4);
        assert.equal(read(), 1);
        assert.equal(string(1024), 'boot_time');
        assert.ok(get(1056) > 0);
        const bootTime = get(1056);
        assert.equal(read(), 1);
        assert.equal(get(1056), bootTime);
        put(12, 5);
        assert.equal(read(), -6);
    }});
});

test('amd64 libkstat reads native headers without truncating data pointers', pi, async () => {
    const {vm} = guest(cpu);
    const buf = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(buf.buffer, buf.byteOffset, buf.length);
    const text = off => new TextDecoder().decode(buf.subarray(off, buf.indexOf(0, off)));
    await run({vm, enter(sys) {
        sys.commitExec(64);
        buf.set(new TextEncoder().encode('/dev/kstat\0'));
        const fd = sys.fileCall(5, 4096, 0);
        assert.ok(fd >= 3);
        const read = () => sys.fileCall(54, fd, 0x4b02, 4096);
        buf.fill(0);
        data.setBigUint64(8, 0x100000001n, true);
        assert.equal(read(), -12);
        assert.equal(data.getBigUint64(8, true), 0x100000001n);
        assert.equal(data.getUint32(128, true), 5);
        assert.equal(data.getBigUint64(136, true), 5n * 184n);
        data.setBigUint64(120, 0x100001400n, true);
        assert.equal(read(), -14);
        data.setBigUint64(120, 5120n, true);
        assert.equal(read(), 1);
        assert.equal(text(1024 + 184 + 56), 'system_pages');
        assert.equal(text(1024 + 368 + 88), 'zone_misc');
        data.setUint32(16, 2, true);
        assert.equal(read(), 1);
        assert.equal(text(1024), 'zonename');
        assert.equal(data.getBigUint64(1056, true), 5168n);
        assert.equal(text(1072), 'global');
        data.setUint32(16, 3, true);
        assert.equal(read(), -12);
        assert.equal(read(), 1);
        assert.equal(text(1072), 'state_begin');
        assert.equal(buf[1103], 3);
        assert.ok(data.getBigInt64(1104, true) > 0n);
    }});
});

test('libsocket pairs two existing local streams with independent directions', pi, async () => {
    const {vm} = guest(cpu);
    const buf = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    await run({vm, enter({socketCall: sock, fileCall: file}) {
        const a = sock(230, 1, 2, 0), b = sock(230, 1, 2, 0);
        assert.ok(a >= 3 && b > a);
        assert.equal(file(3, a, 4104, 4), -134);
        assert.equal(sock(231, 8192), -14);
        buf.set([a, a]);
        assert.equal(sock(231, 4096), -22);
        buf.set([a, b, 42, 73]);
        assert.equal(sock(231, 4096), 0);
        assert.equal(sock(231, 4096), -133);
        assert.equal(sock(240, a, 4104, 4), 4);
        assert.equal(file(4, b, 4108, 4), 4);
        assert.equal(file(3, b, 4112, 4), 4);
        assert.equal(sock(237, a, 4116, 4), 4);
        assert.deepEqual([...buf.slice(4, 6)], [42, 73]);
        assert.equal(file(6, a), 0);
        assert.equal(file(3, b, 4104, 4), 0);
        assert.equal(file(4, b, 4104, 4), -32);
        assert.equal(file(6, b), 0);
    }});
});

test('AF_UNIX stream limits control partial writes and readiness without dropping queued bytes', pi, async () => {
    const {vm} = guest(cpu);
    const buf = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    await run({vm, enter({socketCall: sock, fileCall: file, pollFiles}) {
        const a = sock(230, 1, 2, 0), b = sock(230, 1, 2, 0);
        const send = 0x1001, recv = 0x1002;
        buf.set([a, b, 0, 4, 42, 73]);
        assert.equal(sock(231, 4096), 0);
        const set = (fd, option, bytes) => {
            buf[2] = bytes;
            return sock(246, fd, 0xffff, option, 4104, 4);
        };
        const get = (fd, option) => {
            assert.equal(sock(245, fd, 0xffff, option, 4104, 4108), 0);
            assert.equal(buf[3], 4);
            return buf[2];
        };
        assert.equal(get(a, send), 1024 * 1024);
        assert.equal(set(a, send, 256 * 1024), 0);
        assert.equal(set(b, recv, 256 * 1024), 0);
        assert.equal(get(b, recv), 256 * 1024);
        assert.equal(set(a, send, 0), -22);
        assert.equal(set(a, send, 1024 * 1024 + 1), -132);
        assert.equal(sock(246, a, 0xffff, send, 8192, 4), -14);
        assert.equal(get(a, send), 256 * 1024);

        buf.set([a, 4], 16);
        assert.equal(set(a, send, 4), 0);
        assert.equal(sock(240, a, 4112, 8, 0x200), 4); // MSG_NOSIGNAL
        assert.equal(sock(240, a, 4112, 8, 0x80), -11); // MSG_DONTWAIT
        assert.equal(sock(237, b, 4120, 8, 0x200), -48);
        assert.equal(pollFiles(4160, 1, 1), 0);
        assert.equal(set(b, recv, 2), 0);
        assert.equal(file(4, a, 4112, 4), -11);
        assert.equal(file(4, b, 4112, 8), 8);
        assert.equal(file(3, b, 4120, 8), 4);
        assert.equal(buf[6], 42);
        assert.equal(pollFiles(4160, 1, 1), 1);
        assert.equal(file(4, a, 4112, 4), 2);
        assert.equal(file(6, b), 0);
        assert.equal(sock(240, a, 4112, 8, 0x200), -32);
        assert.equal(file(6, a), 0);
    }});
});

test('UDP loopback is private to a guest with independent IPv4 and IPv6 ports', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter({socketCall: sock, fileCall: file}) {
        for (const af of [2, 26]) {
            const a = sock(230, af, 1, 0), b = sock(230, af, 1, 17);
            assert.ok(a >= 3 && b > a);
            bytes.fill(0);
            bytes.set([af, 0, 42, 2]);
            bytes.set(af === 2 ? [127, 0, 0, 1] : [0], 4);
            const last = af === 2 ? 7 : 23;
            bytes[last] = 1;
            assert.equal(sock(232, a, 4096, 32), 0);
            assert.equal(sock(232, b, 4096, 32), -125);
            bytes[last] = 2;
            assert.equal(sock(242, b, 4200, 3, 0, 4096, 32), -128);
            bytes[last] = 1;
            assert.equal(sock(235, b, 4096, 32), 0);
            bytes.set([7, 8, 9], 104);
            assert.equal(file(4, b, 4200, 3), 3);
            assert.equal(sock(240, b, 4200, 3, 0), -11);
            assert.equal(sock(237, a, 4300, 1, 2), 1);
            assert.equal(file(3, a, 4300, 3), 3);
            assert.deepEqual([...bytes.slice(204, 207)], [7, 8, 9]);
            assert.equal(sock(237, a, 4300, 3), -11);
            assert.equal(file(6, b), 0);
            assert.equal(sock(237, b, 4300, 3), -9);
        }
    }});
});

test('ifconfig enumerates both families and an absent interface leaves the shell usable', pi, async () => {
    const shell = guest(cpu, undefined, ['/sbin/sh', '-c',
        'ifconfig && ifconfig -a && ipadm show-addr; ifconfig bogus; print status=$?; uname -s']);
    shell.mountUsr = true;
    const {result} = await run(shell);
    assert.equal(result.exitCode, 0);
    assert.equal(result.output.match(/inet 127\.0\.0\.1 netmask ff000000/g)?.length, 2);
    assert.equal(result.output.match(/inet6 ::1\/128/g)?.length, 2);
    assert.match(result.output, /127\.0\.0\.1\/8/);
    assert.match(result.output, /status=1\nSunOS\n$/);
});

test('completion follows guest mounts and cwd without running any shell text', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const scratch = new Uint8Array(sys.memory.buffer, Number(sys.completionBuffer()), 1024);
        scratch.fill(0);
        assert.equal(sys.completionLookup(1), -2);
        scratch.fill(65);
        assert.equal(sys.completionLookup(0), -78);
        assert.equal(complete(sys, 'ifcon').suffix, 'fig ');
        assert.equal(complete(sys, 'cat rel').hint, 'No matches');
        assert.equal(complete(sys, 'cd /us').suffix, 'r/');
        assert.equal(sys.shellUsr(), 0);
        assert.equal(complete(sys, 'cat /etc/release | gre').hint.includes('grep'), true);
        assert.equal(complete(sys, 'ls /usr/bi').suffix, 'n/');
        bytes.set(new TextEncoder().encode('/etc\0'));
        assert.equal(sys.fileCall(12, 4096), 0);
        assert.equal(complete(sys, 'cat rel').suffix, 'ease ');
        assert.equal(complete(sys, 'cat ../etc/sock').suffix, '2path.d/');
        assert.equal(complete(sys, 'cat $(pwd)').hint, 'No matches');
        assert.equal(sys.consoleSize(), 0);
    }});
});

test('mounted hostname, isalist and Bash use the kernel identity', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c',
        'hostname && isalist && bash -c "echo hello"']);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.equal(result.output, 'unkernel\namd64 i386\nhello\n');
});

test('service directories support fchown and relative opens after fchdir', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    bytes.set(new TextEncoder().encode('/etc/svc/volatile/test-dir\0'));
    bytes.set(new TextEncoder().encode('service.log\0'), 128);
    bytes.set(new TextEncoder().encode('/etc/svc/volatile/test-dir/service.log\0'), 256);
    await run({vm, enter(sys) {
        const f = sys.fileCall;
        assert.equal(f(80, 4096, 0o755), 0);
        const fd = f(5, 4096, 0);
        assert.ok(fd >= 3);
        assert.equal(f(94, 99, 15, 65), -9);
        assert.equal(f(94, fd, 15, 65), 0);
        assert.equal(f(94, fd, 16, -1), 0);
        assert.equal(f(94, fd, 17, -2), -22);
        assert.equal(f(217, fd, 4608), 0);
        assert.equal(view.getUint32(512 + 32, true), 16);
        assert.equal(view.getUint32(512 + 36, true), 65);
        assert.equal(f(120, fd), 0);
        assert.ok(f(5, 4224, 0x502, 0o600) >= 3);
        assert.ok(f(5, 4352, 0) >= 3);
        assert.equal(f(12, 4096), 0);
        assert.equal(f(12, 4352), -20);
        assert.equal(sys.methodCred(141, 15), 0);
        assert.equal(f(94, fd, 15, 65), -1);
    }});
});

test('fixed resource limits use the whole LP64 value and reject core dumps', pi, async () => {
    const {vm} = guest(cpu);
    const view = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        assert.equal(sys.wideLimit(4, 4096, 65536), 0);
        assert.equal(view.getBigUint64(0, true), 0n);
        assert.equal(view.getBigUint64(8, true), 0n);
        assert.equal(sys.setLimit(4, 4096, 65536, 1), 0);
        view.setBigUint64(8, 1n << 32n, true);
        assert.equal(sys.setLimit(4, 4096, 65536, 1), -1);
        assert.equal(sys.setLimit(4, 4096, 65536, 0), 0);
        assert.equal(sys.wideLimit(5, 4096, 65536), 0);
        assert.equal(sys.setLimit(5, 4096, 65536, 1), 0);
        view.setBigUint64(0, 257n, true);
        assert.equal(sys.setLimit(5, 4096, 65536, 1), -22);
        view.setBigUint64(0, 255n, true);
        assert.equal(sys.setLimit(5, 4096, 65536, 1), -48);
        assert.equal(sys.setLimit(5, 8184, 65536, 1), -14);
    }});
});

test('directory descriptors, narrow UFS stats, sync and wide limits', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    await run({vm, enter(sys) {
        const f = sys.fileCall;
        bytes.set(new TextEncoder().encode('/etc\0'));
        const fd = f(5, 4096, 0);
        assert.equal(f(120, 99), -9);
        assert.equal(f(120, fd), 0);
        assert.equal(f(103, 4096, 4352), 0);
        assert.equal(f(104, fd, 4608), 0);
        assert.equal(view.getUint32(256+32, true), 1);
        assert.deepEqual(bytes.slice(256, 356), bytes.slice(512, 612));
        bytes.set(new TextEncoder().encode('release\0'));
        assert.equal(f(120, f(5, 4096, 0)), -20);
        assert.equal(sys.wideLimit(5, 4352, 65536), 0);
        assert.equal(view.getBigUint64(256, true), 256n);
        assert.equal(view.getBigUint64(264, true), 256n);
    }});
    const {result} = await run(guest(cpu, undefined, ['/sbin/sh', '-c',
        'sync && netstrategy']));
    assert.equal(result.exitCode, 0);
    assert.match(result.output, /ufs none none/);
});

test('System V IPC enumeration writes only the count and rejects invalid pointers', () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    for (const [call, op] of [[49, 4], [52, 4], [53, 3]]) {
        let status;
        const invoke = (ptr, mode = 64, subcode = op) => processCall({
            ax: () => BigInt(call), bits: () => mode, arg64: () => BigInt(ptr),
            store: vm.store, result32: rc => { status = rc; }
        }, {}, [subcode, 4096, 1, ptr >>> 0]);
        for (const mode of [32, 64]) {
            bytes.fill(42);
            assert.ok(invoke(4100, mode));
            assert.equal(status, 0);
            assert.deepEqual([...bytes.slice(0, 9)], [42, 42, 42, 42, 0, 0, 0, 0, 42]);
            for (const ptr of [0, 8192, 0xfffffffe]) {
                assert.ok(invoke(ptr, mode));
                assert.equal(status, -14);
            }
        }
        assert.ok(invoke(2 ** 32 + 4096));
        assert.equal(status, -14);
        assert.equal(bytes[0], 42);
        assert.equal(invoke(4100, 64, op - 1), false);
    }
});

test('stock ipcs lists all three empty System V IPC namespaces', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c', 'ipcs && ipcs -a']);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /Message Queues:\nShared Memory:\nSemaphores:\n/);
    assert.match(result.output, /QNUM.*\nMessage Queues:\n.*NATTCH.*\nShared Memory:\n.*NSEMS.*\nSemaphores:\n$/);
});

test('a stopped foreground guest command returns status 125 and preserves the prompt', pi, async () => {
    const lines = ['x=21', 'cd /etc', 'ipcrm -q 0', 'print status=$?', 'pwd', 'print $((x*2))', 'exit 0'];
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-i', '-p'], () => lines.shift());
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.equal(result.failures[0].code, 49);
    assert.match(result.output, /syscall 49 .*command stopped \(125\)/);
    assert.match(result.output, /\nstatus=125\n.*\n\/etc\n.*\n42\n/);
});

test('a full transcript leaves room for the next line of input', pi, async () => {
    const {vm} = guest(cpu);
    vm.map(4096n, 6);
    await run({vm, enter(sys) {
        for (let i = 0; i < 18; i++)
            assert.equal(sys.fileCall(4, 1, 4096, 4096), 4096);
        assert.ok(sys.consoleSize() <= 65536);
        assert.equal(sys.consoleNotice(257), 0n);
        assert.equal(sys.feed(4096), 0);
        assert.equal(sys.fileCall(3, 0, 4096, 4096), 4096);
    }});
});

test('curl loads its large PI shared libraries within the default heap', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c', 'curl --version']);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.match(result.output, /^curl \d+\..*libcurl\//);
    assert.ok(result.objects.some(path => path?.includes('libcrypto')));
});

test('guest clock layouts and nanosleep suspend and resume through JSPI', pi, async () => {
    const {vm} = guest(cpu);
    const view = new DataView(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, async enter(sys) {
        const clock = WebAssembly.promising(sys.clockCall);
        assert.equal(await clock(191, 3, 4096, 12345n), 0);
        assert.equal(view.getInt32(0, true), 12);
        assert.equal(view.getInt32(4, true), 345000000);
        assert.equal(await clock(156, 4096, 0, 12345n), 0);
        assert.equal(view.getInt32(4, true), 345000);
        assert.equal(await clock(191, 4, 8192, 0n), -14);
        view.setInt32(0, 0, true);
        view.setInt32(4, 1000000000, true);
        assert.equal(await clock(199, 4096, 0, 0n), -22);
        view.setInt32(4, 2000000, true);
        const start = sys.monotonic();
        assert.equal(await clock(199, 4096, 0, 0n), 0);
        assert.ok(sys.monotonic() - start >= 2000000n);
    }});
});

test('/dev/poll tracks eventfd edges, descriptor reuse and both DP_POLL layouts', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset);
    page.set(new TextEncoder().encode('/dev/poll\0'), 0);
    page.set(new TextEncoder().encode('/dev/eventfd\0'), 32);
    await run({vm, enter(sys) {
        const f = sys.fileCall, poll = f(5, 4096, 2), fd = f(5, 4128, 2);
        assert.ok(poll >= 3 && fd > poll);
        const ctl = (events, token, offset = 64) => {
            data.setInt32(offset, fd, true);
            data.setUint16(offset + 4, events, true);
            data.setBigUint64(offset + 8, token, true);
        };
        const token = 0x1cafedabba123456n, edge = 0x6001;
        ctl(edge, token);
        assert.equal(f(4, poll, 4160, 16), -48);
        assert.equal(f(54, poll, 0xd004, 0), 0);
        assert.equal(f(4, poll, 4160, 15), -22);
        assert.equal(f(4, poll, 8192, 16), -14);
        assert.equal(f(4, poll, 4160, 16), 16);
        assert.equal(f(4, poll, 4160, 16), -17);
        data.setBigUint64(128, 1n, true);
        const query = () => f(54, poll, 0xd001, 4352);
        data.setUint32(256, 4608, true);
        data.setUint32(260, 1, true);
        assert.equal(query(), 0);
        assert.equal(f(4, fd, 4224, 8), 8);
        data.setUint32(256, 8192, true);
        assert.equal(query(), -14);
        data.setUint32(256, 4608, true);
        assert.equal(query(), 1);
        assert.equal(data.getUint32(512, true), 1);
        assert.equal(data.getBigUint64(516, true), token);
        assert.equal(query(), 0);
        assert.equal(f(3, fd, 4224, 8), 8);
        assert.equal(f(4, fd, 4224, 8), 8);
        assert.equal(query(), 1);
        ctl(0x800, 0n);
        ctl(1, 42n, 80);
        assert.equal(f(4, poll, 4160, 32), 32);
        assert.equal(query(), 1);
        assert.equal(data.getBigUint64(516, true), 42n);
        const dup = f(62, fd, 0, 5);
        assert.equal(f(6, fd), 0);
        assert.equal(f(5, 4128, 2), fd);
        assert.equal(query(), 1);
        assert.equal(f(6, dup), 0);
        assert.equal(f(4, fd, 4224, 8), 8);
        assert.equal(query(), 0);
        assert.equal(f(4, poll, 4160, 16), -2);
        assert.equal(f(4, poll, 4176, 16), 16);
        sys.commitExec(64);
        data.setBigUint64(264, 1n, true);
        assert.equal(query(), -14); // high pointer bits from the old 32-bit count
        data.setUint32(260, 0, true);
        assert.equal(query(), 1);
        assert.equal(f(4, poll, 4160, 16), 16);
        assert.equal(query(), 0);
    }});
});

test('pipe write edges rearm after a full queue drains', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    page.set(new TextEncoder().encode('/dev/poll\0'));
    await run({vm, enter(sys) {
        const f = sys.fileCall, poll = f(5, 4096, 2);
        assert.equal(f(54, poll, 0xd004, 0), 0);
        // Four watchers with dedicated stdin, stdout and stderr need 12 pairs.
        for (let i = 0; i < 12; i++) assert.equal(f(42, 4160, 0), 0);
        const first = data.getInt32(64, true), peer = data.getInt32(68, true);
        data.setInt32(80, first, true);
        data.setUint16(84, 0x2004, true); // POLLET | POLLOUT
        data.setBigUint64(88, 77n, true);
        assert.equal(f(4, poll, 4176, 16), 16);
        data.setUint32(128, 4352, true);
        data.setUint32(132, 1, true);
        const query = () => f(54, poll, 0xd001, 4224);
        assert.equal(query(), 1);
        assert.equal(data.getUint32(256, true), 4);
        assert.equal(data.getBigUint64(260, true), 77n);
        assert.equal(query(), 0);
        assert.equal(f(4, peer, 4096, 1), 1);
        assert.equal(query(), 0); // a read edge does not rearm a write watch
        for (let i = 0; i < 256; i++) assert.equal(f(4, first, 4096, 4096), 4096);
        assert.equal(f(4, first, 4096, 1), -11);
        assert.equal(f(3, peer, 4608, 1), 1);
        assert.equal(query(), 1); // no poll in between the full and writable states
        assert.equal(query(), 0);
        assert.equal(f(6, peer), 0);
        assert.equal(query(), 1);
        assert.equal(data.getUint32(256, true), 0x10); // POLLHUP
    }});
});

test('blocked pipe LWPs keep their pending transfer through peer writes, EOF and close/reuse', pi, async () => {
    const {vm} = guest(cpu);
    const buf = new Uint32Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 1024);
    await run({vm, enter(sys) {
        const f = sys.fileCall;
        assert.equal(f(42, 4672, 0), 0);
        const [a, b] = buf.slice(144, 146);
        assert.equal(sys.waitPipe(a, 0, 4704, 4), 0);
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        buf[9] = 56 * 8 + 3;
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        assert.equal(f(3, a, 4704, 4), -11);
        assert.equal(sys.waitPipe(a, 0, 4704, 4), 2);
        assert.equal(sys.switchLwp(0), 0);
        buf[151] = 42;
        assert.equal(f(4, b, 4700, 4), 4);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.parkError(), 5); // 4 bytes plus one
        assert.equal(buf[152], 42);
        assert.equal(f(3, a, 4704, 4), -11);
        assert.equal(sys.waitPipe(a, 0, 4704, 4), 2);
        assert.equal(f(6, b), 0);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.parkError(), 0); // EOF
        assert.equal(f(6, a), 0);

        assert.equal(f(42, 4672, 0), 0);
        assert.equal(sys.waitPipe(a, 0, 4704, 4), 2);
        assert.equal(f(6, a), 0);
        assert.equal(f(6, b), 0);
        assert.equal(f(42, 4672, 0), 0);
        assert.equal(f(4, b, 4700, 4), 4);
        assert.equal(sys.switchLwp(0), 1);
        assert.equal(sys.parkError(), -9);
        assert.equal(f(3, a, 4704, 4), 4);
    }});
});

test('a timed DP_POLL yields to a peer LWP and wakes on a pipe write', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset);
    page.set(new TextEncoder().encode('/dev/poll\0'), 512);
    await run({vm, async enter(sys, files, events, promising) {
        const f = sys.fileCall, poll = f(5, 4608, 2);
        const wait = promising(sys.waitDevpoll);
        assert.equal(f(54, poll, 0xd004, 0), 0);
        assert.equal(f(42, 4672, 0), 0);
        const first = data.getInt32(576, true), second = data.getInt32(580, true);
        data.setInt32(608, first, true);
        data.setInt16(612, 0x6001, true);
        data.setBigUint64(616, 91n, true);
        assert.equal(f(4, poll, 4704, 16), 16);
        data.setUint32(640, 5120, true);
        data.setUint32(644, 1, true);
        data.setUint32(648, 3, true);
        const start = sys.monotonic();
        assert.equal(await wait(poll, 4736), 0);
        assert.ok(sys.monotonic() - start >= 3000000n);
        data.setUint32(648, 15000, true);
        assert.equal(await wait(poll, 4736, 1), -62); // offline boot inspection
        data.setUint32(648, 3, true);
        assert.equal(await wait(poll, 4736, 1), 0);
        data.setUint32(648, 10000, true);
        assert.equal(await wait(poll, 4736, 1), -62); // cumulative across calls
        assert.equal(sys.context32(0, 4096, 0xdfff0000, 0xe0000000), 0);
        data.setUint32(36, 56 * 8 + 3, true);
        assert.equal(sys.createLwp(4096, 0, 0), 2);
        data.setUint32(648, 1000, true);
        assert.equal(f(54, poll, 0xd001, 4736), -11);
        assert.equal(await wait(poll, 4736), 2);
        assert.equal(sys.switchLwp(0), 0);
        assert.equal(sys.exitLwp(), -11);
        const delay = sys.exitDelay();
        assert.ok(delay > 0n && delay <= 1000000000n);
        assert.equal(f(4, second, 4608, 1), 1);
        assert.equal(sys.exitDelay(), 0n);
        assert.equal(sys.exitLwp(), 1);
        assert.equal(sys.parkError(), 2); // count plus one, 1 reserved for port_getn
        assert.equal(data.getUint32(1024, true), 1);
        assert.equal(data.getBigUint64(1028, true), 91n);
    }});
});

test('eventfd shares its counter across dup and reports poll readiness', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    page.set(new TextEncoder().encode('/dev/eventfd\0'));
    const view = new DataView(page.buffer, page.byteOffset, page.byteLength);
    await run({vm, enter(sys) {
        const f = sys.fileCall;
        const fd = f(5, 4096, 0x800082);
        assert.equal(fd, 3);
        view.setInt32(64, fd, true);
        view.setInt16(68, 1, true);
        assert.equal(sys.pollFiles(4160, 1, 1), 0);
        assert.equal(f(3, fd, 4224, 8), -11);
        view.setBigUint64(128, 7n, true);
        assert.equal(f(4, fd, 4224, 8), 8);
        assert.equal(sys.pollFiles(4160, 1, 1), 1);
        assert.equal(view.getInt16(70, true), 1);
        const dup = f(62, fd, 0, 4);
        assert.equal(f(54, dup, 0x65666401, 0), 0);
        assert.equal(f(3, dup, 4224, 8), 8);
        assert.equal(view.getBigUint64(128, true), 1n);
        assert.equal(f(54, fd, 0x65666401, 0), 0);
        assert.equal(f(3, fd, 8192, 8), -14);
        assert.equal(f(3, fd, 4224, 8), 8);
        assert.equal(view.getBigUint64(128, true), 6n);
        assert.equal(sys.pollFiles(4160, 1, 1), 0);
    }});
});

test('curl can transfer an immutable file from the guest UFS volume', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c', 'curl -sS file:///etc/release']);
    runtime.mountUsr = true;
    const {result} = await run(runtime);
    assert.equal(result.exitCode, 0);
    assert.match(result.output, /SmartOS \d{8}T\d{6}Z/);
});

test('ZFS control ABI and namespace generation cookies', pi, async () => {
    const runtime = guest(cpu);
    const {vm} = runtime;
    const map = addr => new Uint8Array(vm.memory.buffer, Number(vm.map(BigInt(addr), 6)), 4096);
    const page = map(4096);
    map(8192);
    const dst = map(12288);
    // zfs_cmd_t has fixed-width pointers in both guest data models.
    const zc = new DataView(page.buffer, page.byteOffset, page.length);
    const dest = 1040, size = 1048, filled = 1056, cookie = 3400;
    runtime.enter = sys => {
        page.set(new TextEncoder().encode('/dev/zfs\0'));
        const fd = sys.fileCall(5, 4096, 2);
        assert.ok(fd >= 3);
        assert.equal(sys.diskFd(fd), 0);
        assert.equal(sys.fileCall(3, fd, 4096, 1), -6);
        assert.equal(sys.fileCall(4, fd, 4096, 1), -6);
        const ioctl = (cmd, ptr = 4096) => sys.fileCall(54, fd, cmd, ptr);
        assert.equal(ioctl(0x5a00), -48); // POOL_CREATE
        assert.equal(ioctl(0x5a02), -48); // POOL_IMPORT
        assert.equal(ioctl(0x5a04, 0), -14);
        page.fill(0);
        assert.equal(ioctl(0x5a04), -12); // required nvlist size
        const n = Number(zc.getBigUint64(size, true));
        assert.ok(n > 0 && n < dst.length);
        assert.equal(zc.getUint32(filled, true), 1);
        const generation = zc.getBigUint64(cookie, true);
        assert.notEqual(generation, 0n);
        zc.setBigUint64(cookie, 0n, true);
        zc.setBigUint64(dest, 0x100003000n, true);
        assert.equal(ioctl(0x5a04), -14);
        zc.setBigUint64(cookie, 0n, true);
        zc.setBigUint64(dest, 12288n, true);
        dst.fill(0xff);
        assert.equal(ioctl(0x5a04), 0);
        assert.equal(zc.getBigUint64(cookie, true), generation);
        assert.equal(dst[0], 0); // NV_ENCODE_NATIVE
        assert.equal(dst[n], 0xff);
        assert.equal(ioctl(0x5a04), -17); // unchanged namespace
        assert.equal(sys.processInfo(55, 16, 4), 0); // SC_GETNSWP
        assert.equal(sys.processInfo(55, 16, 1), -48);
    };
    await run(runtime);
});

test('amd64 zpool import worker scans all four label regions on a blank disk', pi, async () => {
    const reads = [], workers = [];
    const trace = (event, call, args, vm) => {
        if (event === 256 && call === 159) workers.push(vm.bits());
    };
    const runtime = guest(cpu, trace, ['/sbin/sh', '-c',
        'zpool import -d /dev/dsk zones; print status=$?']);
    runtime.mountUsr = true;
    const size = 2 ** 32, chunk = 65536;
    runtime.disk = {
        size,
        async read(off, [bytes]) {
            reads.push([off, bytes.length]);
            bytes.fill(0);
        },
        async write() { assert.fail('unexpected disk write'); },
        async flush() {}
    };
    const {result} = await run(runtime, 128);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /no such pool available\nstatus=1/);
    assert.ok(workers.includes(64));
    assert.deepEqual(reads, Array.from({length: 16}, (_, i) =>
        [i < 8 ? i * chunk : size - (16 - i) * chunk, chunk]));
});

test('stock zpool and zfs inspect the namespace and dry-run the disk without creating a pool', pi, async () => {
    const calls = [];
    const trace = (event, call, args) => {
        if (event === 256 && call === 54) calls.push(args[1]);
    };
    const runtime = guest(cpu, trace, ['/sbin/sh', '-c',
        'zpool status; zpool list; zfs list; zpool create -n zones c0t0d0; print dry=$?; ' +
        'zpool create zones c0t0d0; print actual=$?; zpool status zones']);
    runtime.mountUsr = true;
    let writes = 0;
    runtime.disk = {
        size: 2 ** 32,
        async read(off, [bytes]) { bytes.fill(0); },
        async write() { writes++; },
        async flush() {}
    };
    const {result} = await run(runtime, 128);
    assert.deepEqual(result.failures, []);
    assert.match(result.output, /no pools available\nno pools available\nno datasets available/);
    assert.match(result.output, /would create 'zones'[\s\S]*c0t0d0\ndry=0/);
    assert.match(result.output, /cannot create 'zones':[\s\S]*actual=1/);
    assert.match(result.output, /cannot open 'zones': no such pool/);
    assert.ok(calls.includes(0x5a04));
    assert.ok(calls.includes(0x5a00));
    assert.ok(calls.includes(0x5a05));
    assert.equal(writes, 0);
});

test('tzsync is a read-only zero page and supports the libc counter mapping', pi, async () => {
    const runtime = guest(cpu);
    const {vm} = runtime;
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    page.set(new TextEncoder().encode('/var/run/tzsync\0'));
    runtime.enter = sys => {
        assert.equal(sys.initArenas(), 1);
        assert.equal(sys.fileCall(5, 4096, 2), -13);
        const fd = sys.fileCall(5, 4096, 0);
        assert.ok(fd >= 3);
        assert.equal(sys.fileCall(3, fd, 4096, 4096), 4096);
        assert.ok(page.every(v => v === 0));
        assert.equal(sys.fileCall(3, fd, 4096, 1), 0);
        assert.equal(sys.mapFile(0, 4, 3, 1, fd, 0), -48);
        assert.equal(sys.mapFile(0, 4097, 1, 1, fd, 0), -22);
        assert.equal(sys.mapFile(0, 4, 1, 1, fd, 4096), -22);
        const base = sys.mapFile(0, 4, 1, 1, fd, 0);
        assert.ok(base > 0);
        assert.equal(sys.fileCall(6, fd), 0);
        assert.equal(vm.load8(base), 0);
        assert.equal(vm.store(base, 42), -1);
    };
    await run(runtime);
});

test('long listings reuse libc timezone data across every directory entry', pi, async () => {
    const runtime = guest(cpu, undefined, ['/sbin/sh', '-c', 'ls -la /usr/bin >/dev/null']);
    runtime.mountUsr = true;
    const {result} = await run(runtime, 128);
    assert.equal(result.exitCode, 0);
    assert.deepEqual(result.failures, []);
    const attempts = result.opens.filter(o => o.path === '/var/run/tzsync');
    assert.ok(attempts.length > 0 && attempts.length <= 2);
    assert.ok(attempts.every(o => o.result >= 0));
});

test('root remount enables volatile accounting without opening the rest of /var/adm', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const put = (offset, value) => page.set(new TextEncoder().encode(value + '\0'), offset);
    put(0, '/devices/ramdisk:a');
    put(32, '/');
    put(48, 'ufs');
    put(64, '/var');
    put(96, '/var/adm/utmpx');
    put(160, '/var/adm/other');
    await run({vm, enter({fileCall: file, mountUfs}) {
        const stat = (op, source) => {
            assert.equal(file(op, source, 4608), 0);
            return data.getUint32(512 + 76, true);
        };
        assert.equal(stat(218, 4160), 1);
        assert.equal(file(5, 4192, 0x302, 0o644), -13);
        assert.equal(mountUfs(4096, 4128, 0x124, 4144), 0);
        assert.equal(stat(218, 4160), 0);
        assert.equal(stat(218, 4128), 1);
        const dir = file(5, 4160, 0);
        assert.equal(stat(219, dir), 0);
        assert.equal(file(5, 4256, 0x302, 0o644), -30);
        const fd = file(5, 4192, 0x302, 0o644);
        assert.ok(fd >= 3);
        assert.equal(file(4, fd, 4096, 3), 3);
        assert.equal(file(6, fd), 0);
        const read = file(5, 4192, 0);
        assert.equal(file(3, read, 4608, 4), 3);
        assert.deepEqual(page.slice(512, 515), page.slice(0, 3));
        assert.equal(file(6, read), 0);
    }});
});

test('repository overlay preserves archive handles and only follows its boot backup link', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const put = (offset, name) => page.set(new TextEncoder().encode(name + '\0'), offset);
    put(0, '/devices/ramdisk:a');
    put(32, '/');
    put(48, 'ufs');
    put(64, '/etc/svc/repository.db');
    put(96, '/etc/svc/repository.db-journal');
    put(144, '/etc/svc/repository.db-sibling');
    put(192, '/etc/svc/repository-boot');
    put(240, '/etc/svc/repository-boot-20270101_010101');
    put(304, 'repository-boot-20270101_010101');
    put(352, 'repository-boot-../outside');
    await run({vm, enter({fileCall: file, mountUfs, methodCred}) {
        const mount = flags => mountUfs(4096, 4128, flags, 4144);
        const db = 4096 + 64, alias = 4096 + 192, buf = 4096 + 512;
        const original = file(5, db, 0);
        assert.ok(original >= 3);
        assert.equal(file(5, db, 2), -30);
        assert.equal(mount(0x125), -48);
        assert.equal(mount(0x124), 0);
        const writable = file(5, db, 2);
        assert.ok(writable > original);
        assert.equal(file(218, db, buf), 0);
        assert.equal(data.getUint32(512 + 76, true), 0); // ST_RDONLY clear
        assert.equal(file(219, original, buf), 0);
        assert.equal(data.getUint32(512 + 76, true), 1);
        assert.equal(file(173, original, buf, 1, 0), 1);
        const byte = page[512];
        page[512] ^= 0xff;
        assert.equal(file(174, writable, buf, 1, 0), 1);
        assert.equal(mount(0x124), 0);
        assert.equal(file(173, writable, buf, 1, 0), 1);
        assert.equal(page[512], byte ^ 0xff);
        assert.equal(file(173, original, buf, 1, 0), 1);
        assert.equal(page[512], byte);
        assert.equal(file(5, 4192, 0x502, 0o600), 5);
        assert.equal(file(5, 4240, 0x502, 0o600), -30);
        assert.equal(file(5, 4336, 0x502, 0o600), 6);
        assert.equal(file(89, 4448, alias), -30);
        assert.equal(file(89, 4400, alias), 0);
        assert.equal(file(90, alias, buf, 256), 31);
        assert.deepEqual(page.slice(512, 543), page.slice(304, 335));
        assert.equal(file(5, alias, 0x20000), -90); // O_NOFOLLOW
        assert.equal(file(4, 6, buf, 1), 1);
        const linked = file(5, alias, 0);
        assert.equal(file(3, linked, buf, 1), 1);
        assert.equal(file(10, alias), 0);
        assert.equal(file(5, alias, 0), -2);
        assert.equal(file(33, 4336, 0), 0);
        assert.equal(methodCred(141, 15), 0);
        assert.equal(mount(0x124), -1);
        assert.equal(file(5, db, 2), -13);
        assert.equal(file(10, db), -13);
    }}, 128);
});

test('SQLite rollback can truncate a RAM file and grow it without stale data', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const view = new DataView(page.buffer, page.byteOffset, page.length);
    page.set(new TextEncoder().encode('/tmp/journal\0'));
    await run({vm, enter({fileCall: file}) {
        const fd = file(5, 4096, 0x502, 0o600);
        const resize = size => {
            view.setBigInt64(132, BigInt(size), true);
            return file(62, fd, 27, 4224);
        };
        assert.equal(file(174, fd, 4096, 4, 16382), 4);
        assert.equal(resize(-1), -22);
        assert.equal(resize(8388609), -27);
        view.setInt16(130, 1, true);
        assert.equal(resize(0), -48);
        view.setInt16(130, 0, true);
        assert.equal(resize(16383), 0);
        assert.equal(resize(16386), 0);
        assert.equal(file(173, fd, 4608, 4, 16382), 4);
        assert.deepEqual([...page.slice(512, 516)], [47, 0, 0, 0]);
    }});
});

test('contract members can read their service identity without getting control rights', pi, async () => {
    const {vm} = guest(cpu);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const data = new DataView(page.buffer, page.byteOffset, page.length);
    const put = (offset, name) => page.set(new TextEncoder().encode(name + '\0'), offset);
    const service = 'svc:/network/early-admin:default';
    put(0, '/system/contract/process/template');
    put(64, '/proc/self/psinfo');
    put(128, '/system/contract/process/1/status');
    put(192, '/system/contract/process/1/ctl');
    put(512, service);
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        const template = file(225, 4096, 2);
        data.setUint32(256, 3, true);
        data.setUint32(260, service.length + 1, true);
        data.setUint32(264, 4608, true);
        assert.equal(file(54, template, 0x63747403, 4352), 0);
        assert.equal(file(54, template, 0x63747400, 0), 0);
        assert.equal(sys.fork32(0, 0), 2);
        sys.commitExec(32);
        const proc = file(5, 4160, 0);
        assert.equal(file(3, proc, 5120, 336), 336);
        assert.equal(data.getInt32(1024 + 224, true), 1);
        assert.equal(file(5, 4288, 1), -13);
        const status = file(5, 4224, 0);
        assert.ok(status >= 3);
        const read = () => file(54, status, 0x63747300, 5120);
        page.fill(0, 1024);
        data.setUint32(1064, 2, true);
        assert.equal(read(), 0);
        const size = data.getUint32(1068, true);
        assert.ok(size > 12 && size <= 2048);
        data.setUint32(1088, 8192, true);
        assert.equal(read(), -14);
        data.setUint32(1088, 6144, true);
        assert.equal(read(), 0);
        const fields = new TextDecoder().decode(page.slice(2048, 2048 + size));
        assert.ok(fields.includes('ctps_members\0') && fields.includes('ctps_svc_fmri\0'));
        assert.ok(fields.includes(service + '\0'));
        sys.commitExec(64);
        assert.equal(file(173, proc, 5120, 416, 0, 0), 416);
        assert.equal(data.getInt32(1024 + 280, true), 1);
        page.fill(0, 1024);
        data.setUint32(1064, 1, true); // CTD_FIXED
        assert.equal(read(), 0);
        const fixed = Number(data.getBigUint64(1072, true));
        assert.ok(fixed > 12 && fixed < size);
        data.setBigUint64(1096, 0x100001800n, true);
        assert.equal(read(), -14);
        data.setBigUint64(1096, 6144n, true);
        assert.equal(read(), 0);
        assert.ok(new TextDecoder().decode(page.slice(2048, 2048 + fixed)).includes(service + '\0'));
        sys.finishChild(0);
    }});
});

test('image staging grows past 8 MiB, stays sparse and frees chunks after unlink', pi, async () => {
    const {vm} = guest(cpu);
    const bytes = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    const put = path => bytes.set(new TextEncoder().encode(path + '\0'));
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        const mb = 1024 * 1024;
        put('/var/tmp/download');
        const fd = file(5, 4096, 0x502, 0o600);
        assert.ok(fd >= 3);
        const seek = n => assert.equal(sys.seek(fd, BigInt(n), 0), n);
        bytes.set([11, 22, 33, 44], 128);
        for (const end of [8 * mb, 248683168, 504 * mb]) {
            seek(end - 2);
            assert.equal(file(4, fd, 4224, 4), 4);
            seek(end - 3);
            bytes.fill(99, 160, 165);
            assert.equal(file(3, fd, 4256, 5), 5);
            assert.deepEqual([...bytes.slice(160, 165)], [0, 11, 22, 33, 44]);
        }
        seek(512 * mb - 1);
        assert.equal(file(4, fd, 4224, 1), 1);
        assert.equal(file(4, fd, 4224, 1), -27);
        assert.equal(sys.stageBytes(), 0); // sparse reads
        assert.equal(file(10, 4096), 0);
        seek(248683168);
        assert.equal(file(3, fd, 4256, 2), 2);
        assert.deepEqual([...bytes.slice(160, 162)], [33, 44]);
        assert.equal(file(6, fd), 0);
        assert.equal(file(5, 4096, 0x502, 0o600), fd);
        seek(249000000);
        assert.equal(file(4, fd, 4224, 1), 1);
        seek(248683168);
        assert.equal(file(3, fd, 4256, 2), 2);
        assert.deepEqual([...bytes.slice(160, 162)], [0, 0]);
        assert.equal(file(6, fd), 0);
        const trunc = file(5, 4096, 0x202);
        assert.equal(file(3, trunc, 4256, 2), 0);
    }});
});

test('image staging round-trips the selected compressed dataset', {skip: !process.env.PI || !process.env.STAGE_FILE}, async () => {
    const {vm} = guest(cpu);
    const input = readFileSync(process.env.STAGE_FILE);
    const page = new Uint8Array(vm.memory.buffer, Number(vm.map(4096n, 6)), 4096);
    await run({vm, enter(sys) {
        const file = sys.fileCall;
        page.set(new TextEncoder().encode('/var/tmp/compressed.file\0'));
        const fd = file(5, 4096, 0x502, 0o600);
        assert.ok(fd >= 3);
        for (let offset = 0; offset < input.length; offset += page.length) {
            const chunk = input.subarray(offset, offset + page.length);
            page.set(chunk);
            assert.equal(file(4, fd, 4096, chunk.length), chunk.length);
        }
        assert.equal(sys.stageBytes(), 0); // writes
        assert.equal(sys.seek(fd, 0n, 0), 0);
        for (let offset = 0; offset < input.length; offset += page.length) {
            const chunk = input.subarray(offset, offset + page.length);
            assert.equal(file(3, fd, 4096, page.length), chunk.length);
            assert.equal(Buffer.compare(page.subarray(0, chunk.length), chunk), 0);
        }
        assert.equal(file(3, fd, 4096, 1), 0);
        const expected = input.length >= 64 * 1024 * 1024 ? input.length : 0;
        assert.equal(sys.stageBytes(), expected);
        assert.equal(sys.seek(fd, 0n, 0), 0);
        assert.equal(file(3, fd, 4096, page.length), Math.min(page.length, input.length));
        assert.equal(sys.stageBytes(), expected); // rewinding cannot extend the budget
        assert.equal(file(6, fd), 0);
        page.set(new TextEncoder().encode('/var/tmp/compressed.file\0'));
        assert.equal(file(10, 4096), 0);
    }}, 512);
});
