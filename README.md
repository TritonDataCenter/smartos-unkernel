# SmartOS on Unkernel

An experimental browser port of SmartOS using the x86 emulator from
[Unkernel](https://github.com/pithings/unkernel). Try the
[hosted preview](https://tritoncloud.io/try-smartos/) or build locally.
The interactive shell runs the platform image's Korn shell and utilities.
Use [zpool create](ZPL.md) for a writable /zones on a dedicated browser disk.
Full service startup and native zones remain unavailable.
The preview can lag behind this branch. See the [roadmap](ROADMAP.md)
for milestones and the tests that establish native-zone readiness.

## Build locally

Use Zig 0.16.0, LLVM 22 with
wasm-ld and ld.lld, make and Node 24 with WebAssembly memory64 and JSPI enabled.
The boot and test targets pass `--experimental-wasm-jspi` to Node 24.
Set `JSPI_FLAGS=` for a runtime with JSPI enabled by default. The browser
build also needs npm for the pinned Binaryen build tool, awk and rpcgen.
From the project directory, use a sibling checkout of
[illumos-joyent](https://github.com/TritonDataCenter/illumos-joyent)
or set UTS to an existing checkout's usr/src/uts directory.
For a fresh setup with the tested revision run

    git clone https://github.com/TritonDataCenter/illumos-joyent.git ../illumos-joyent
    git -C ../illumos-joyent checkout --detach e59aad51d0474c280bba5998bd94193020929763
    make deps
    make boot test audit
    make serve

Set KW to an existing checkout at the revision in Makefile to reuse it.
The stock kwemu library has no external Zig package dependencies.
The audit checks the tracked emulator inputs and runs Clang's static
analyzer. It does not check for published vulnerabilities in upstream
source. Run `npm audit --prefix compat` to check the browser build dependency.

### Browser compatibility

The worker probes for 64-bit tables, memory64 and JavaScript Promise
Integration (JSPI). When all three are present it loads boot.wasm and
cpu-jit32.wasm with up to 8 GiB of kernel heap. Only the CPU module's
WebAssembly indices are 32-bit. Guest code and data addresses remain
64-bit for amd64 processes. The native worker uses
kwemu's JIT for hot x86 blocks. If the JIT assets fail to load, it
falls back to the cpu.wasm interpreter. Run `make test-jit` to verify
the packaged modules. See [performance measurements](PERFORMANCE.md).

Other engines, including WebKit 26, load boot32.wasm and cpu32.wasm.
Binaryen lowers the WebAssembly table and memory indices. The guest keeps
its 64-bit pointers and amd64 shell. The compatibility heap tops out at
2 GiB so the module and kernel allocations fit alongside it. Both paths
default to 128 MiB. For asynchronous imports, Asyncify saves wasm frames
in three separate 64 KiB pages for boot, the worker thread and a guest
system call. The browser fetches only the pair it uses.

With `PI` set to the unpacked archive, `make test` builds both memory
models before exercising the whole-disk offsets and ioctls. No separate
site build is needed for these disk tests.
Run `make test-compat` for local boot tests without JSPI. For a browser
test with a real download, install Playwright WebKit and run
`BROWSER=webkit python3 tests/demo.py` after `make site`.

## Early kernel execution

Run `make boot` for a fresh single-CPU kernel instance. This requires
awk and rpcgen in addition to the tools above. The standalone boot
target needs only illumos sources without PI. Running with PI also needs kwemu. Leave PI unset to run without
a disk. Set PI to the unpacked boot_archive to test boot_ufs as well.

The boot entry establishes CPU 0, process 0, LWP 1 and thread 0. It
uses the common cpu_list_init, lgrp_init stages 1 and 2, and main from
illumos. The wasm startup checks the global update lock, thread links,
CPU membership and locality group before it grows the linear heap.
It runs vmem_init and checks a page allocation, write and free.
Then kmem_init constructs both generations of kernel caches using the
illumos list, AVL, formatting and slab code. The platform uses resident
memory, no large pages, no slab kstats and no /etc/system overrides.

The checkpoint at the call to streams_msg_init counts live caches, then
calls disp_cpu_init under cpu_lock. The test uses the system priority range
plus interrupt levels and checks every queue and bitmap entry. At the
tested revision there are 66 caches before thread_init and 110 priorities.
STREAMS and the rest of kmem_init have not run. The cooperative dispatch
test runs at this checkpoint inside startup.
Each instance has a fresh heap (128 MiB by default). Machine settings
offer powers of two from 16 MiB through 8 GiB (2 GiB in compatibility
mode). The browser must be able to reserve the selected range. This setting sizes the
kernel heap only. The separate 288 MiB x86 process limit is unchanged. Discard the instance
after the host receives the intentional stop. A trap is a test failure.

The build in boot.mk uses link-time optimization. The declaration of
startup as noreturn drops the unreachable remainder of main, and inlining
the two lgroup stages drops the unused NUMA and later boot paths.
There are no unresolved kernel imports in this module. The only host
callbacks include reporting, halt, synchronous boot reads, asynchronous data disk I/O, TCP, clocks, timer
suspension, stack suspension, user entry and byte access to user mappings. The partial object link below is still incomplete.

### Two kernel threads

`boot/threads.c` runs the common thread_init cache setup and stops that
initialization at label_init. It supplies an early project 0 object and a
256 KiB resident stack for a new kernel thread in process 0. The real
illumos thread_create queues the worker via the SYS class. Both threads
use the same priority. Each cooperative yield requeues the caller at the
tail and calls swtch. The common dispatcher chooses the next thread.

`boot/switch.c` implements resume on CPU 0. `boot/context.S` saves
__stack_pointer in the outgoing PCB and restores the incoming C stack.
`boot/stacks.mjs` uses JSPI or Asyncify to suspend and resume the corresponding wasm
call frames. Thread numbers in the trace are kernel debugger IDs (t_did).
The boot thread has ID 0 and owns LWP 1. The worker has ID 1 and acquires an LWP only during user entry.

The expected sequence is `0 → 1 → 0 → 1 → 0 → 1 → 0`. The boot thread
checks its stack marker across handoffs. The worker checks boot mutex
ownership and sleeps twice using illumos condvar.c and sleepq.c.
The first cv_timedwait wakes via cv_signal and cancels its deadline.
The second wait expires after one tick (10 ms). The worker verifies
mutex reacquisition and sleep queue removal before reading the optional
archive on its own stack. On return, thread_stop
leaves it stopped and swtch resumes the boot thread. The last line reads
the CPU switch counter and queue depth. A worker error rejects the run.

The /dev/eventfd counter supports nonblocking 64-bit reads and writes,
semaphore mode and readiness queries. Polling covers regular files,
counters, /dev/null, /dev/zero and console descriptors. This includes the Rust runtime's
zero-timeout check of stdin, stdout and stderr for closed descriptors.
An indefinite console input wait requires a single stdin descriptor.
A finite timeout suspends this worker. Other poll combinations can return ENOTSUP.
Try `curl -sS file:///etc/release` for a guest-local transfer.

Guest clock_gettime reads wall, monotonic and thread user time. gettimeofday
and wall-clock timestamps use browser milliseconds. nanosleep suspends the
single worker through JSPI, so other guest threads wait as well. It does
not deliver signals or bypass the shell timeout.

The platform clock in boot/clock.c uses monotonic time for lbolt and
deadlines, and wall time for thread creation. It supports one outstanding
relative realtime callout at tick resolution. With no queued work the
boot thread suspends via JSPI, rechecks the deadline on return and runs
the cv_wakeup callback. The normal setrun path makes the worker runnable.
The SYS sleep hook has a typed no-op to satisfy wasm indirect calls.

Only this pair runs. There is no preemption, interrupt delivery, blocking
on contended locks, idle loop or reaper. The thread, turnstile and stack
live until the instance is discarded. Early scheduler support in
`boot/sched_support.c` assumes one CPU and no microstate
accounting, processor groups or tracing. This test bypasses the rest of
thread_init, including credentials, zones and resource controls.

### Early UFS reads

With PI set, the resumed worker calls the real bufs_ops in illumos usr/src/common/fs/ufsops.c. The adapter in boot/ufs.c
provides diskread, kernel heap storage for boot metadata and temporary
vmem buffers for the files. It checks two uncompressed i386 ELFs, copies
them to the host and unmounts boot_ufs after the linker run. Use a trusted local PI only.
The boot reader assumes valid filesystem metadata. It is a standalone
reader, separate from the kernel VFS and its pathname lookup. The two
files are limited to 32 MiB each and must fit in the available kernel
heap. Guest exec and spawn support one level of #! with an absolute
interpreter and one optional argument. Before /usr mounts, the i386 recovery shell handles
/bin/sh and /usr/bin/sh. Mounted sessions use the real PI shell,
including the child shells used by Node for external commands. The PI's 32-bit Node interpreter can
run JavaScript such as `/usr/node/bin/node -e 'process.exit(6*7)'`. V8 reserves PROT_NONE memory without consuming user
frames and commits page-aligned ranges inside that reservation with
private anonymous MAP_FIXED. Unmapping a page releases the frame while
the arena reservation lasts until exec or exit. Executing a script also needs the V8 runtime and the
services used by that script.

The official December PI's `imgadm --version` runs through the guest interpreter. The
legacy utssys uname call supplies five short fields. The loader rejects
the PI's optional Node 0.10 DTrace provider with ENOTSUP because this
kernel has no DTrace helper device. This selects the JavaScript fallback
shipped with Node.

### Mixed i386 and amd64 execution

The standalone worker can exec dynamically linked ELF64 amd64 programs
alongside i386 ones. Try the PI's own tools in the console.

    isainfo -b
    isalist
    ps -ef
    w
    prstat -c -Z 1 1
    /usr/bin/amd64/ksh93 -c 'ps -ef'

The amd64 runtime linker is loaded on first use. Its stack, TLS, syscall
registers, stat, directory, signal action, time and wait records use LP64.
Native getcontext reports the signal mask and stack bounds. The stack
registration pointer and getrlimit values are also 64-bit. Restoring a
native register context remains unsupported. A runtime can replace the
bottom page of its initial stack with a private anonymous mapping and
use mprotect(PROT_NONE) to guard it. Restoring access preserves its data.
Mappings are confined to the low 4 GiB and the resident frame limit still
applies. The guest kernel identifies itself as wasm64. Signal delivery
frames and several device ABIs still require i386.
See [process reporting](procfs.md) and [session accounting](sessions.md)
for the fields currently available. In the browser, run
`prstat -Z` for repeated samples or `prstat -c -Z 1 1` for a snapshot.
The worker streams its console at guest sleeps and progress updates.
Stop or Ctrl+C ends the current foreground child chain with status 130
and returns to the same prompt. This is cooperative cancellation, without
SIGINT handler delivery. It cannot interrupt shell builtins or active door
calls. Selecting text preserves Ctrl+C for copying.

### Native-zone prerequisites

The following commands exercise the real guest administration tools.
They are diagnostic probes on the standalone Wasm guest only. The
base-64-lts 24.4.1 UUID comes from smartos-live's build instructions.

    imgadm --version
    imgadm import 2f1dc911-6401-4fa4-8e9d-67ea2e39c271
    vmadm list
    print '{"brand":"joyent","alias":"browser-test","image_uuid":"2f1dc911-6401-4fa4-8e9d-67ea2e39c271","autoboot":false,"ram":256}' | vmadm create

The Rust image supports `imgadm --version`, `imgadm sources` and an
empty `imgadm list`. With a writable `zones` pool and no relay, import
reaches the resolver and reports `getaddrinfo ENOTFOUND` with status 1.
The guest HTTP runtime opens /dev/poll for epoll compatibility, then
registers an eventfd and a pipe. The adapter supports eight poll sets
of 32 watches each. It handles level and edge notifications,
descriptor duplication, close and timed waits across cooperative LWPs.
If the last runnable worker exits during a timed poll, the guest yields
until a peer wakes and retries the same exit. An untimed pipe still needs
a producer or consumer to make progress.
Pipe watches track read and write edges independently. Sixteen pipe
pairs allow four vminfod watchers to each open stdin, stdout and stderr.
The service waits for all four watchers before it loads the VM inventory.
IPv4 TCP streams support read and write watches and vectored writes.
Unbounded sleeps without a runnable peer remain unsupported.

To test offline lookup and a delayed response from a local Wisp test
double on a fresh disposable pool, run
`RUST_IMGADM=1 ZPL=1 PI=/path/to/rust.ufs node --experimental-wasm-jspi --test tests/zpl.test.mjs`.
The test serves a manifest and a one-byte file to the Rust client.
The WebSocket double never opens an external connection. The guest
checks ancestry, locks /var/run/img.<uuid>.import.lock and verifies the
download in /var/tmp/.imgadm-downloads. This fixture is not a ZFS stream.
The guest replaces its manifest under /var/imgadm/images and requests
a temporary dataset with `canmount=noauto` and a quota. If the import
fails, imgadm removes its manifest and destroys the empty staging dataset.
This cleanup is limited to an unmounted, empty `zones/<uuid>-partial`
filesystem with the expected properties on the writable browser pool.
Datasets with files, snapshots, children or a clone origin are protected.
Generic dataset and snapshot destruction remain unsupported.
While /zones is mounted, /var/imgadm/images points to the pool's
/zones/.imgadm directory. This cache holds image metadata across boots
on that disk. Without the mount the cache is volatile. Mounting the disk
hides any volatile entries until unmount, without copying them to the disk.
The guest keeps the parent /var/imgadm directory in place until unmount.
Other /var/imgadm files and import locks remain volatile. Rust `imgadm list`
and `imgadm get <uuid>` consult ZFS for installed datasets before using
their manifests. The restart test creates a UUID dataset and snapshot
explicitly to test discovery independently of stream import.

Run both successful imports separately from the malformed stream test
with `RUST_IMGADM=1 ZPL=1 PI=/path/to/rust.ufs node --experimental-wasm-jspi --test tests/imgadm.test.mjs`.
A local WebSocket double supplies the pinned gzip fixtures to the guest
over Wisp. The larger filesystem expands beyond the child socket's 256 KiB
and the pipe's 1 MiB. For each case, a new guest starts with only its disk,
clones @final and checks the file length and checksum. The test also checks
the image UUID, version and compressed digest via imgadm list and get.
It never connects to an external image service or relay.

To exercise the full import, build the site and supply the locally cached
base-64-lts 24.4.1 manifest and gzip file alongside the Rust PI.

    make site
    PI=/path/to/rust.ufs BASE_MANIFEST=build/base-64-lts.json \
        BASE_ZFS=build/base-64-lts.zfs.gz node --experimental-wasm-jspi \
        --test --test-name-pattern='cached base' tests/imgadm.test.mjs

This opt-in test gives the kernel a 512 MiB heap and a disposable 4 GiB
disk. The local relay feeds at most four 64 KiB frames at a time, pausing
until the guest consumes them. This measures the guest import path with
a paced source. A remote relay can still overrun the bounded Wisp input queues.
After import the test checks the saved manifest in a fresh kernel,
clones @final, and reads the release file from the clone offline.
When a full pipe blocks the guest writer, a ready child can run before
unrelated timer threads put the process to sleep.

To exercise the browser worker and a real WebSocket on loopback, use
Python 3.11 or later with Playwright, Chromium and websockets 16.0. Run
after building the site. This test uses the same pinned files and only
answers two HTTP requests for the manifest and dataset. It cannot forward
connections. Increase PACE (seconds between 64 KiB frames) for slower
devices. The default is 0.026. Allow several minutes for the import.

    PI=/path/to/rust.ufs BASE_MANIFEST=build/base-64-lts.json \
        BASE_ZFS=build/base-64-lts.zfs.gz python3 tests/base-import.py

The test closes Chromium after import and opens a new process using
the same disposable profile. Wisp is off for the second boot. The saved
manifest, snapshot GUID and release file must match the reference image.

### Copy local files into a fresh shell

Start a trusted image. Open Storage and choose up to eight files, then
select **Reboot with files**. This ends the old session. Only this reboot
copies them to /var/tmp, with mode 0600 and no overwrite. The page does
not upload the files or store them for future visits. The guest can read
them and can send data through a configured relay. Files must fit in half
the selected kernel heap, up to 512 MiB total. Use unique names of up to
100 ASCII letters, digits, dots, underscores and hyphens starting with a
letter or digit. Closing Settings discards the selection.

To save a file without rebooting, write it to /var/tmp in the running
shell, for example `uname -a > /var/tmp/system.txt`. At the main prompt
open Storage, enter `system.txt` and choose **Prepare download**. Click
the download link to save that copy. Editing the name, closing Settings
or restarting discards the link. This reads a single regular file up to
8 MiB with the same name rules as uploads. Copy a file from a mounted
dataset into /var/tmp first.

For an offline install in the Rust shell, select a 512 MiB heap, attach
a disposable ZFS disk and copy the manifest and dataset together. Create
the zones pool once on a blank disk. Adjust the names as needed.

    imgadm install -m /var/tmp/base-64-lts.json -f /var/tmp/base-64-lts.zfs.gz
    imgadm list

Save the [base-64-lts manifest](https://images.smartos.org/images/2f1dc911-6401-4fa4-8e9d-67ea2e39c271)
and [compressed dataset](https://images.smartos.org/images/2f1dc911-6401-4fa4-8e9d-67ea2e39c271/file)
using Save Link As or use the links in Storage. The expected dataset is
248,683,168 bytes with SHA-256
`4e4bd73f41ec214bd36b44455c1785a540a434fa9a4679f0de889bfdcb24296c`.
The guest checks the size and SHA-1 recorded in the manifest during install.

With exactly one .json and one .gz file selected, Storage shows the
command for those names before and after the file-copy reboot. The
linked release's UUID and literal `file` also work as names. The page never
executes it automatically. The Chromium preview installed base-64-lts
24.4.1 and a fresh browser process verified the saved manifest digest,
snapshot GUID and the release file on a read-only clone.

To exercise staging with Playwright after building the site, run
`PI=/path/to/boot_archive python3 tests/staging.py`.

For an offline install test in Node, use the same files and change the test name
pattern to 'staged base'. This test writes the manifest and gzip to
guest /var/tmp, then runs `imgadm install`. Both paths check that the
promoted @final retains the original snapshot GUID after restart.

TCP keepalive and TCP_NODELAY are unavailable through Wisp and the
Rust client logs both warnings. Staging under /var/tmp can use up
to 512 MiB per file as the selected heap allows. Large images require a
larger heap. Rust imgadm can install the small gzip-compressed filesystem
fixture in tests/source-before.zfs.gz.b64. The guest receives the stream,
renames the snapshot to @final and removes the empty holder. The full base-64-lts 24.4.1
image has passed a paced local import and offline install in Node and Chromium.
Its v5 clone mounts read-only by default. The [explicit writable mount](ZPL.md#receive-a-full-filesystem-stream)
permits single-block appends and in-place edits to eligible files. Booting a zone remains unverified.

After building the site, run
`IMGADM_INSTALL=1 PI=/path/to/rust.ufs python3 tests/zones.py`
to install the compressed test image on a fresh browser disk. The test
checks `imgadm list` and `imgadm get` before and after reopening the disk
and reads a clone of the image's original snapshot. Run separately from `ZFS_RECEIVE=1`
because both tests use the same image UUID.

The standalone browser console mounts tmpfs on /var/run before opening
shells. This is the same mount as `mount -F tmpfs swap /var/run` in a
guest without this setup. A second mount returns EBUSY. The SMF boot
path still mounts /var/run through fs-minimal. Whole-file flock(3C)
locks follow the open description through dup and fork until unlock or
the last close. They conflict with POSIX locks on the same file. A
contended blocking request currently returns EAGAIN.

The live kernel exposes only the global zone. With the Rust image, use
Run init with networking off, wait for inspection and open the shell.
`/usr/vm/sbin/vminfo ping` should print `pong` and `vmadm list` should
print its column headings. The standalone shell skips service startup
and still reports `connect ECONNREFUSED`. Creating a running VM still requires the image
dataset and a working zone lifecycle.

#### Persist a zone configuration

On a newly created, mounted `zones` pool, use the stock tools’ alternate
root to store XML and the zone index on ZFS. The first command creates
a fresh configuration directory and copies the guest’s own templates.
It stops if that directory already exists. Run it once per disk.

    mkdir -p /zones/etc /zones/var/run && mkdir /zones/etc/zones && cp /etc/zones/index /etc/zones/SUNW*.xml /zones/etc/zones/
    zonecfg -R /zones -z demo "create -b; set zonepath=/zones/demo; set brand=joyent; verify; commit; info"
    zoneadm -R /zones list -cv

Edit the saved configuration. The stock utility uses a hard link to
back up the XML while committing its replacement. This change records
a preference only.

    zonecfg -R /zones -z demo "set autoboot=true; verify; commit"

After restarting with the same disk, check the original UUID, the
updated autoboot value and the configured state.

    zonecfg -R /zones -z demo info
    zoneadm -R /zones list -cv

The entry is configured only. No zone is installed or booted, and the
ordinary `zoneadm list -cv` still shows only the running global zone.
After an edit, stock `zoneadm -R` may print the path stored in the
index (`/demo`). The `zonecfg -R` info command includes the alternate
root (`/zones/demo`). Keep this alternate root separate from any live
guest’s writable configuration store.

Run `ZONECFG=1 PI=/path/to/rust.ufs python3 tests/zones.py` after
`make site` to verify configuration and recovery with the Rust PI.

No process has been started by main.
The PI test compares every byte to the independent JS archive reader.

## Independent user-mode test

The freestanding wasm64 module runs one x86 address space per instance
with up to 288 MiB of simulated physical RAM. It builds the Sv48-format tables
kwemu expects, starts in 32- or 64-bit mode and returns to the caller
on traps. The adapter recognizes the illumos i386 syscall vector 0x91
and fast trap 0xd2 at the faulting PC. See illumos
`usr/src/uts/intel/sys/trap.h` and the i386 and amd64 libc `inc/SYS.h`.
The CPU test checks trap entry. It lacks a booted kernel and devices.
For local experiments only. Review kwemu's GPL terms and the CDDL before
distributing a combined build.

## Route to a Triton founder

1. Exercise the platform image's ELF interpreter and both user ABIs.
2. Bring up illumos startup, memory management, kernel threads, a console
   and a statically selected set of kernel modules. Reach a shell with real
   fork, exec, signals and timers. Then start init and SMF.
3. Connect the optional data disk to ZFS, create a persistent zones pool,
   virtual NICs and native zones. Verify a cold restart with data intact.
4. Exercise the single-node bootstrap described in
   `mariana-trench/docs/installation.md`. Run triton-fdb0 and triton-tritond,
   complete the coordinator handoff to triton-fdb1 and triton-tritond1,
   and verify the CLI after restart. Measure memory for both pairs live
   at once before assuming the browser can host them. Hardware guests and
   multi-node convergence are outside this first target.

## Boot archive test

    export PI=/absolute/path/to/i86pc/amd64/boot_archive
    make probe test audit
    make serve

Go to http://127.0.0.1:8048/ to run early startup in a fresh worker.
Open **What’s new** beside the startup heading to read the changelog
without downloading an image. **Settings → What’s new** opens the same
notes during a session. Add new entries at the top of #changes in index.html.
Choose **Download and start shell** for the standalone Korn shell.
The default fetches the [January 1 Rust tools test image](https://us-central.manta.mnx.io/nick.wilkens@mnxsolutions.com/public/try-smartos/experimental/smartos-browser-only-rust-tools-20270101-r2-9f018bb948fc.tgz)
(222 MiB). This is a disposable browser archive with a locked root password
and unreleased ZFS changes. Do not install it on a host or use it with
bhyve. It contains the boot archive from platform 20261227T152814Z with
a browser-specific sysinfo collector.
The checkbox selects the [official December 7 release](https://us-central.manta.mnx.io/Joyent_Dev/public/SmartOS/20261207T202507Z/index.html)
(210 MiB). To limit startup memory on
mobile Safari, the app checks each successive 4 MiB block against its
pinned SHA-256 before streaming it into the gzip decoder. Only the boot
archive is retained. The app waits for the entire verified stream before
starting the shell. Each download has independent block hashes and tar
offsets in rust-image.mjs and release.mjs. To check both UFS images, run
`SMARTOS_RUST_TGZ=/path/to/test.tgz SMARTOS_TGZ=build/public-platform.tgz
node --test tests/release.test.mjs` with local copies of the two downloads.

### Saved boot images

The transfer is opt-in and cancellable. No PI is bundled in build/site.
When browser storage permits, each public download saves a copy of the
unpacked boot archive in the origin private file system (OPFS). Allow
about 371 MiB for the January test build or 352 MiB for December. On
return, choose the same release and click **Start saved image**.
**Settings → Storage** can remove that copy or start it automatically
on future visits. Auto-start applies to that exact image only. A failed
or interrupted read returns to the chooser without fetching a replacement.

A saved image starts a new shell. No running processes, disk attachment or
relay settings are restored. Manually opened files are never saved.
Removing a copy leaves the running session and both data disks intact.
A quota error or lack of OPFS leaves the downloaded image in memory only.

The cache directory `try-smartos-boot-v1` is separate from the guest disks.
Each filename uses the hash of the ordered binary SHA-256 digests of
4 MiB UFS blocks, including the final short block. Up to two temporary
Web Workers share verification with the page. Each saved boot checks the
size and recalculates that hash against the release pin. When updating
an image, use `archiveDigest` in desktop/boot-cache.mjs on the verified
unpacked file to generate `archiveHash`. The release tests check both pins.

Where session storage is available, a flag lets the tab explain a reload
during startup. No image bytes are stored there. If the page reloads,
close other tabs to free memory or choose an unpacked local archive.
Use Restart with Run init selected to try service startup with that image.
Run `python3 tests/demo.py` after `make site` for the optional network
and browser check. The regular tests do not download the image.

Alternatively choose a trusted, unpacked boot_archive or drop it on the terminal.
By default, the Console opens with the cursor at the `smartos#` prompt.
For startup diagnostics, select **Settings → Machine → Run init** and click
**Reboot**. Open **Trace** to follow service startup.
The worker reads the file locally using FileReaderSync. The server
exposes only build/site. The console shows progress, Kernel shows the
illumos startup log and Trace shows guest operations. A boot times out
after 60 seconds without progress. The shell waits indefinitely for input.
While a command runs, the worker reports progress every 32 million guest
instructions. The console stops the worker after 30 seconds without
progress or three minutes per foreground command. Every 4 MiB of new
guest network, staged file or ZFS receive data renews the three-minute
deadline for up to 40 minutes in the active tab. The instruction and dispatch limits
still apply. Loading Node-based tools can take longer than 30 seconds.

Open Settings with the gear in the toolbar or desktop panel. Machine
selects the kernel heap, startup program and verbose output for the next
run. Reboot restarts with the same file. Display adjusts font size,
terminal colors, translucency and wallpaper immediately. Storage shows
the image size and exports diagnostic logs, which can contain local
paths and command arguments. Network configures the optional Wisp relay and shows local ping examples.
The console reports the running shell's ISA directly from the CPU mode at the first prompt.
Settings and the file selection last only for this page. Opening a new
image, restarting or choosing Start shell discards the previous worker
and its temporary files. The optional raw data disk survives a restart.

The interface follows the desktop pattern in Unkernel's web app. The
coast wallpaper is [Paul Jarvis's photograph](https://unsplash.com/photos/gkT4FfgHO5o)
from [Picsum 16](https://picsum.photos/id/16/1920/1280), served locally
under the [Unsplash License](https://unsplash.com/license).

The browser and `make boot` with PI enter kwemu from the running kernel
worker before unmount. JavaScript builds the x86 stack and routes traps.
Platform queries, anonymous reservations and resolvepath run in the same
boot.wasm instance. The illumos syscall and pathname routines use a small
read-only lookuppn adapter in boot/paths.c. It walks paths from the root with
the boot reader, including dot components and short UFS symlinks. It
does not implement vnode operations or credential checks. The guest has
its own page tables. The worker attaches an initial ILP32 proc_t and klwp_t
for the duration of user execution. The child has PID 1, parent 0, a
bootstrap root credential and a global zone record. The common illumos
getpid, getuid, getgid, gtime and umask use that state. It has no PID
hash registration or working service manager.
On PI 20260831T080059Z, init enters main, checks its zone's init PID,
creates /etc/svc/volatile/init.state and reads /etc/ioctl.syscon. These calls can be
traced with the guest callback in exec.mjs.

The worker answers page-size and tick-frequency requests with the common
sysconfig code. boot/files.c supplies up to 256 file descriptors
and per-ABI stat metadata. Commands such as `which ls` can use
`faccessat` with absolute paths or `AT_FDCWD`. The bootstrap applies the
same mode-bit checks as `access` with or without `AT_EACCESS`. Relative
lookups against a directory descriptor are still unsupported.
boot/object.c maps i386 and amd64 ET_DYN library
segments from the same archive, returning matching mmapobj records. The
loader adapter uses a reserved address range starting at 0x60000000,
resident kwemu pages and a maximum of 16 load segments and 128 program
headers per object. The loader streams segments through a 128 KiB buffer,
so a large shared library can exceed the kernel heap size. It rejects
padding requests, writes and unsupported layouts. This path does not
provide demand paging or general-purpose mmapobj.

After /usr is mounted, libc can use read-only MAP_PRIVATE or MAP_SHARED mappings of
immutable regular files for locale tables. Mapping snapshots the file
without moving the open descriptor offset. The mapping must fit within
the file and the adapter accepts at most 8 MiB per mmap request. Only immutable UFS files qualify, so all shared readers see identical
content. The i386 mmap64 path checks the seventh argument and rejects
offsets outside the 32-bit volume range. bootadm uses it to read the 8 KiB
multiboot header from the PI's amd64 unix. Writable, fixed-address and
beyond-EOF file mappings are unsupported. On the test
PI this lets the UTF-8 boot run fs-root to exit 0. SMF then invokes
svc-dlmgmtd, net-ipmgmt and boot-archive.

Newer i386 libc builds use close_range when daemonizing. The worker
closes an inclusive descriptor range, skipping gaps and clamping at its
descriptor limit. CLOSE_RANGE_CLOEXEC and CLOSE_RANGE_CLOFORK set
per-descriptor flags instead. This is used by SmartOS 20261207T202507Z.

Ordinary UFS reads keep the file open and copy in 8 KiB chunks until
the request completes, reaches EOF or encounters an error. Bash can
source the full /lib/sdc/config.sh and /lib/sdc/usb-key.sh scripts in
one read each.
Opening /dev/stdin or /dev/fd/N for reading duplicates a readable
descriptor, including pipes from Bash process substitution. Volatile files
are limited to /tmp, /var/tmp and /etc/svc/volatile with one level of
subdirectories, the mounted /var/run tree, direct children of /var/imgadm,
the contents of /var/imgadm/images when /zones is unmounted, and the
[SMF repository](#writable-smf-repository) during init. These files do not persist across
reboots. ZFS datasets on the separate disk persist independently. boot/ramfile.c
supports 256 private files so SMF logs can coexist with SQLite journals
and temporary files. libc tmpfile(3C) uses /var/tmp. One subdirectory
there can hold staging files such as /var/tmp/.imgadm-downloads/test.
Files created under /var/tmp can grow to 512 MiB. Other volatile files
retain the 8 MiB limit. Both use 16 KiB chunks allocated on demand from
the selected kernel heap. A sparse file reserves only the chunks written
and one pointer table for each additional 8 MiB range touched. The default
128 MiB heap cannot hold the 237 MiB base-64-lts download. Select 512 MiB
or more to stage it. To check the compressed bytes without installing an
image, set PI and STAGE_FILE to the unpacked PI and a compressed dataset,
then run `node --experimental-wasm-jspi --test --test-name-pattern='image staging' tests/live.test.mjs`.
The staging test uses a 512 MiB heap. Sparse regions read as zero. Unlinked
files keep their data until the last open description closes.
The guest can use futimens on volatile descriptors, including the
boot-archive method's touch of /etc/svc/volatile/boot_archive_needs_update.
Explicit timestamps retain nanoseconds. Automatic timestamps have one
second resolution and reads do not update atime. Path-based utimensat
is unsupported. The files disappear on restart.
The process heap can grow by up to 32 MiB from
the last ELF load segment. Shrinking it currently returns ENOMEM.

The command-line `make probe` still uses the independent JS UFS reader.

For automated verification with Python Playwright and Chromium installed,
run `make site && python3 tests/browser.py` with PI set to the reference
image. Node skips the PI integration tests when PI is unset.

The reference PI is 20260831T080059Z. The JS reader supports its UFS1
layout, direct, single-indirect and double-indirect blocks and ordinary
files up to 32 MiB. The newer test image's service repository crosses
the single-indirect boundary. Integration tests read the selected PI
independently to verify libc size, init mapping limits and the checkpoint.
The probe maps
the i386 executable and interpreter, builds a minimal initial stack,
then enters the interpreter. One T_GETHRESTIME request is served with
millisecond resolution. The CPU-only test stops at SYS_systeminfo (139).
The isolated `make probe` serves the machine name query, three anonymous mappings
and a resident memory hint. It stops at resolvepath("/lib/ld.so.1") before
control reaches init. Newer images may use different call sequences.
The clock response is test scaffolding. No kernel image is loaded here.

## Future full-system emulation

The illumos rshyve implementation calls VM_RUN from
`crates/vmm-core/src/hdl/vcpu.rs`. A software backend would need
privileged instructions, address translation, interrupts and timers,
plus integration with memory and device exits. The user-mode kwemu
frontend used here does not implement that contract. Native zones are
the first target for the control plane.

## Running illumos code

kernel.c builds a small standalone wasm64 module from the unchanged
illumos common/syscall/systeminfo.c implementation. It uses the x86 LP64
kernel headers for data definitions. Read-only system, host, ISA and
platform queries use the guest identity. The kernel architecture is wasm64
and the supported executable ISA is i386. Missing hardware and domain
properties return EINVAL to the command. Inlining constant commands lets dead code elimination remove
references to services that are unavailable during bring-up. The test
supplies i86pc as the platform and machine name, implements copyout via
the CPU's user mappings and converts errno to the i386 carry convention.
This exercises real code in isolation. No scheduler, VFS, boot loader or
general syscall dispatch is present. Keep the two modules and image local
pending review of redistribution terms.

## Early memory allocation

arena.c calls vmem_init from the unchanged illumos common/os/vmem.c.
The kernel starts with a 1 MiB linear heap for metadata and creates a
separate 4 MiB virtual address arena starting at 0x40000000. The loader
test uses that arena for private anonymous mappings only. Each request
gets fresh, resident 4 KiB frames in the CPU module. A mapping failure
aborts the entire instance. The test exercises vmem_free separately.
The live i386 worker handles munmap for runtime linker unloads. It drops
page table entries, flushes kwemu translations and zeroes recycled frames
before reuse. Anonymous virtual reservations stay allocated until exec or
exit. Full smmap32, as_map and segvn integration remains pending.

early.c assumes one CPU with cooperative switching. Mutexes check ownership.
There is no periodic interrupt, background reclamation or kstat registry.
Only the separate linker test uses probe_support.c in place of kmem.
The separate probe still traps on waits and cache allocations. Replace this support
before enabling preemption. Tests cover arena exhaustion, reuse, coalescing and
access across a page boundary.

## Partial kernel build

Run `make -j4 core` with LLVM 22 (including llvm-nm), awk and rpcgen on
PATH. This target compiles 22 unmodified illumos C files and links them
into a relocatable wasm64 object, build/core.o. The object includes the
real main, dispatcher, threads, address spaces, kmem, vmem, pathname
lookup, UFS, ELF exec and selected system calls. The build generates
privilege and RPC headers locally. ELF and UFS module entry points get
distinct names so they can coexist in a static link. See core.mk for the
exact inputs and header flags. The test verifies the expected symbols.

This object is separate from the browser probe. A relocatable link
accepts unresolved symbols. Inspect build/core.undefined for the remaining
references. The count includes globals, toolchain symbols and services
from omitted subsystems. It is not a count of functions to implement.
On e59aad51d0, Clang reports two nonliteral format warnings from
common/fs/ufs/ufs_vnops.c at lines 2323 and 2327.

The early startup target supplies initial CPU and thread state. common/os/main.c enters the global lock and calls
lgrp_init before startup. Compiling i86pc/os/startup.c directly fails at
intel/asm/mmu.h because it emits privileged x86 CR4 operations. The wasm
platform needs to describe its linear memory and page tables directly.
The x86 ABI definitions used in this cross-compile are provisional.
The early startup target has no VFS root mount. It uses boot_ufs for process images.

### Initial i386 thread

The interpreter's PT_SUNWDTRACE supplies the initial %gs base. The CPU
adapter installs a kwemu TLS descriptor and exposes the illumos selector.
libc can allocate aligned private pages with MAP_ALIGN, read the fixed
2 MiB stack limit, query its initial context and register a stack pointer.
This covers general registers, stack and the current signal mask.
The worker supports up to 256 cooperative x86 LWP IDs per image. On
i386 libc builds a stack via uucopy and supplies its TLS base in ESP
and stack in UESP. On amd64 it supplies a native ucontext with FSBASE,
RDI and RSP. Thread creation supports the libc startup convention with
null FS and GS selectors. All LWPs still share a single CPU.
The worker switches kwemu registers, signal masks and stack pointers at
continue, yield and park. The LWPs share memory and descriptors.
A blocking pipe read or write can yield to a runnable peer before the
worker schedules another process. This lets imgadm feed zfs receive while
its other threads drain stdout and stderr. Closing the waiting descriptor
cancels the transfer so a reused descriptor cannot receive stale I/O.
Secondary LWPs can exit when a peer is runnable. If the last runnable
secondary LWP tries to exit while a peer is waiting for a child to drain a
pipe, the scheduler lets the child run and retries the exit. The waiting
thread gets the result of its original write once. A wait for a specific
joinable secondary LWP works before or after exit. The main LWP can
also wait for any joinable secondary with `_lwp_wait(0)`. A process
waiting for a peer that needs pipe input can yield to its parent.
The first waiter
consumes the departed ID, and subsequent waits return ESRCH. Exit releases
the active contract template and marks the schedctl slot free. The
worker answers lwp_kill(id, 0) probes and reuses retired IDs after
reaching the ID limit. Waiting for any LWP, joining the initial LWP,
last-thread process exit and preemption remain unavailable.
In svc.startd the second LWP enters the configd launch path. During
fork1 libc suspends the main LWP while it waits for the repository.

### Signal setup

The startup process uses illumos sigaction32, setsigact, sigpending,
sigprocmask and lwp_sigmask. Both ABIs use the illumos sigaltstack
syscall to query and register a per-thread stack. Fork inherits it and
exec disables it. Delivery on an alternate stack remains unsupported.
Masks are reflected in GETCONTEXT. The
guest maps one schedctl page at 0xc0000000 per VM. Per-LWP slots
expose cooperative dispatch state and the libc park flag. This avoids
libc's fallback self-wakeup loop. Scheduling class controls return
ENOTSUP. Cancellation and shared signal-block updates remain incomplete.
The worker delivers a pending SIGCLD on sigsuspend and before a blocking
event port wait using an i386 signal frame. libc invokes init's handler, which reaps its child with waitid,
and returns via SETCONTEXT. The i386 path also restores integer contexts
saved by libc for siglongjmp outside a signal handler. This preserves
thread-local state when Bash sources a profile. From the standalone Korn
shell, run `cd /root`, then `bash`, then `. .bash_profile`. Use `exit`
to return to the original shell. Floating-point context restoration,
general asynchronous signal delivery and nested frames are pending.
The reference init reads /etc/default/init and requests the process
contract template. See the limited ctfs interface below.

### Inspecting a stopped boot

When startup stops after the repository daemon registers, choose
**Inspect boot in Korn shell**. This local developer console runs a
new guest process with its own terminal. It cannot log in, resume the
restarter or continue boot. It shares the mounted /usr, volatile files
and resident svc.configd with the stopped boot. Try each command separately.

    svcs -H -o state,fmri svc:/system/filesystem/root:default
    svcprop -p restarter/state system/filesystem/root:default
    svcs -H -o state,fmri svc:/network/ip-interface-management:default
    ipadm show-if
    ipadm show-addr
    cat /etc/svc/volatile/system-filesystem-root:default.log
    svcs -H -o state,fmri svc:/network/datalink-management:default
    exit

On the browser image, filesystem/root, datalink-management and
ip-interface-management report online. The PI's ipmgmtd serves door
requests on /etc/svc/volatile/ipadm/ipmgmt_door. The guest reports
IPv4 and IPv6 loopback addresses. It has no managed physical NIC.
Wisp runs independently of SMF.
The worker retains the boot trace while the shell is open. On exit, it
appends the shell trace and finishes the kernel thread. The original
boot console output is in Trace. For a fast independent session, use
**Start shell** at any time during boot.

The early portfs supports one-shot PORT_SOURCE_FD watches on guest
pipes. PORT_GET and PORT_GETN collect ready endpoints during the call.
A timed i386 PORT_GETN for one event yields to a runnable producer or
sleeps until timeout if the worker is idle. Guest Node uses this while
waiting for image source resolution after running the amd64 zfs child.
Waiting for future pipe events across concurrent workers and timed
multi-event sleeps are unsupported. Empty nonblocking polls report ETIME.

The read-only /dev/random and /dev/urandom devices use the same browser
Web Crypto random source as getrandom. Each read returns up to 4096 bytes.
There is no emulated entropy pool or blocking distinction between devices.

### Interactive browser shell

Opening a trusted PI in the browser runs the standalone shell by default, using
`/usr/bin/amd64/ksh93 -i -p` after mounting /usr. Boot diagnostics and
images lacking the amd64 shell use /sbin/sh (the i386 recovery Korn shell). The -p option skips the normal startup scripts
and their full-screen editing setup. It grants no host permissions.
The standalone shell maps /usr.lgz and mounts /usr read-only, independently
of SMF. The shell path includes /sbin, /usr/bin and /usr/sbin. The boot
diagnostic shell uses the filesystems already mounted by the guest.

Run the offline command inventory against an unpacked PI with

    PI=/path/to/boot_archive node --experimental-wasm-jspi tests/commands.mjs >build/commands.jsonl

This enumerates executable files in the three shell directories, including
aliases. Each path runs once without arguments in its own disposable worker
process, with empty standard input and an eight-second host timeout. List
absolute guest paths as arguments to test a subset. An exit can be usage
help or a command error. Check the code and output before counting successes.
A false exec flag can mean script fallback or image load failure. Recovered
child failures keep their syscall or CPU event in the report.

Use the up and down arrows for history. Tab completes simple command names
and unquoted paths at the cursor without submitting input. It lists ambiguous
matches and inserts their shared prefix. Escape dismisses the list. Shift+Tab
leaves the prompt. The worker reads the UFS directories at the guest's
current working directory and the three default command directories. It
does not evaluate shell expressions, aliases or changes to PATH. Empty and
oversized paths are rejected before directory lookup.
JSPI suspends the worker during a blocking console read or a poll for
standard input. Each submitted line resumes the same guest registers,
memory, variables and descriptors. Try the following lines separately.

    x=21
    print $((x * 2))
    print $KSH_VERSION
    print $(/sbin/zonename)
    uname -a
    cat /etc/release
    ls -l
    ifconfig -a
    ipadm show-addr
    cd /etc
    ls sock2path.d
    pwd
    cd ../sbin
    ./uname -s
    exit

Guest libsocket can connect a pair of AF_UNIX stream descriptors for
child process I/O. These share the bounded full-duplex pipe queues.
Each direction accepts SO_SNDBUF and SO_RCVBUF from 1 byte to 1 MiB.
The smaller of the sender and receiver limits bounds new writes. Reducing
a limit preserves queued data. Rust imgadm uses these options for its
256 KiB child channels. Connected pairs support read, write, send and recv.
MSG_DONTWAIT skips blocking and send accepts MSG_NOSIGNAL. Named
Unix sockets and ancillary data are unavailable.

Each kernel instance owns its lo0 interface and up to 32 IPv4 or IPv6
UDP or raw ICMP echo sockets. The read-only interface ioctls serve ifconfig and ipadm.
These datagrams stay local. Each socket holds one datagram up to 8192
bytes. Empty reads and full queues return EAGAIN. Local IPv4 TCP listeners work on 127.0.0.1
without a relay. Empty accepts and reads return EAGAIN while background
process scheduling is pending. For outbound IPv4 TCP and hostname resolution, configure a trusted Wisp relay and reboot.
See [guest networking](NETWORK.md) for setup, limits and tests.

Restart discards this worker and uses the selected startup mode. The shell
accepts 4095 bytes per line with a 64 KiB transcript. It can run
foreground commands using fork, exec and waitid. PID and process group
queries are local to the guest. Each process has a working directory on
the immutable UFS volumes. Relative opens and executable paths follow
that directory across fork and exec. The worker restores the parent's
directory after a child or a door call. Long listings use pathconf,
readlink and the four base ACL entries derived from ownership and
permission bits. Named and default ACLs, extended attributes and ACL
updates are unsupported. A volatile subdirectory cannot
become the working directory. [Sequential pipelines](sessions.md#shell-pipelines) can buffer
up to 1 MiB per direction while the reader waits. Background job scheduling,
blocking pipelines and a full tty line discipline are unavailable. In the interactive shell, an unsupported syscall or CPU event in a foreground
child reports the PID, event and PC, ends that child with status 125 and
returns to its parent. Limits, failures in the main shell or a door server,
and kernel traps can still stop the session. The console keeps a rolling
64 KiB of output, dropping older text to keep the prompt writable.

### System V IPC inventory

The image's `ipcs` and `ipcs -a` enumerate message queues, shared memory
segments and semaphore sets. The guest supports the `msgids`, `shmids`
and `semids` queries. Each returns a count of zero because this kernel
cannot create System V IPC objects yet. Creation, control and removal
remain unsupported.

### Console

The browser shows the guest's own output separately from the trace.
The /dev/zero device supplies zero-filled reads of up to 64 KiB per call
and discards writes. To check a transfer larger than a pipe buffer, run
`dd if=/dev/zero bs=32768 count=40 2>/dev/null | wc -c` and expect 1310720.
Reads from /dev/null return EOF even when the console has pending input.
The first three descriptors and /dev/console, /dev/syscon, /dev/tty,
/dev/sysmsg and /dev/msglog refer to an output console with a 64 KiB buffer and
shared terminal settings. Input is line-oriented. The adapter
implements selected termios ioctls and reports an 80 by 24 window.
On the reference PI, init opens the process event bundle and /etc/inittab.

### Shell subprocesses

Both x86 ABIs accept spawn with a resolved path. For Rust subprocesses
the guest can reset SIGPIPE and duplicate up to three independent
descriptors onto stdin, stdout and stderr before close-on-exec. Pipe
descriptors support nonblocking mode and polling for data and hangup.
The worker validates the packed argument and
environment regions and loads the new image before allocating a child.
A child inherits file descriptions, so command substitution can capture
output from /sbin/zonename through the existing pipe code. The only
zone name is global. The child still runs to completion before its
parent resumes. PATH search, other custom attributes and other file
actions return ENOTSUP.

### First child

The bootstrap fork adapter supports one foreground child per parent and twelve
child slots per worker, including waiting servers. The /sbin/init worker
can use twelve additional slots for nested service programs. These share
the same open-file pool. When several children have exited, waitid(P_ALL)
selects the oldest completed one first. Otherwise a loop that starts
new helpers can keep a dead background launcher visible to `kill -0`
indefinitely.

The SmartOS vminfod method starts the amd64 daemon through ctrun.
Its fswatcher worker blocks on input and its main thread calls
`thr_join(0)`. The scheduler lets vminfod run while the watcher waits.
The daemon starts three sysevent subscribers for zone status, zone
configuration and ZFS history. All three register callback doors.
The Rust daemon logs `global watchers ready` once it has received
readiness from them and fswatcher. A pending /dev/poll wait lets
its pipe worker answer requests and block again on stdin. The file
watcher can subscribe to /tmp/.sysinfo.json. Updating the file in the
inspection shell wakes the watcher and its parent. The listener can
yield while a peer waits in timed park. The kernel reads and writes
both fields of an amd64 timespec using 64-bit values. The daemon runs zoneadm to load its
initial inventory. It reads native 184-byte /dev/kstat headers and
opens its HTTP listener on 127.0.0.1 port 9090. During offline startup,
an idle process with a local listener in /dev/poll can wait alongside
its supervisor. The scheduler checks for new events before returning
to the client. It restores the listener's own address space before
retrying the poll. This supports request-driven activity, without
background timers while the guest is idle.

At forksys, the worker copies the stopped kwemu instance into a second instance. Like
Unkernel's snapshot handling of free pages, it skips untouched RAM.
Before resuming the child it clears private anonymous pages marked with
MC_INHERIT_ZERO. The parent retains its contents. The mark survives a
second fork and is cleared on unmap.
The allocator keeps recycled frames below its high-water mark, so
the untouched region is one interval. The copy includes the CPU data on both sides. It runs
the child first with its own proc_t, LWP, memory and descriptor table.
Open file descriptions, including offsets, are shared. A successful exec
replaces the guest CPU and image, resets caught signals and closes marked
descriptors. The parent resumes when its child exits or blocks with
a server thread servicing synchronous door requests. waitid can inspect or reap
any matching exit record. The parent can launch another foreground
process while earlier children still await collection. Execution is
serialized, without vfork or full process accounting.

In the reference PI, init launches /sbin/sh as PID 2. It runs the actual
inittab command /sbin/autopush -f /etc/iu.ap. That command exits 1 because
the privileged STREAMS autopush device is missing. PID 1 resumes and updates
its state file. After handling SIGCLD it launches /sbin/soconfig
as PID 3 through a second /sbin/sh invocation.

### Run a PI program directly

With PI exported, run a single i386 program instead of init in a fresh
worker. All three commands use the archive's own executable and libraries.

    make all
    node --experimental-wasm-jspi boot/run.mjs /sbin/sh -c 'x=6; print $((x * 7)); print $KSH_VERSION'
    node --experimental-wasm-jspi boot/run.mjs /sbin/uname -a
    node --experimental-wasm-jspi boot/run.mjs /usr/bin/cat /etc/release

The CLI writes the combined console and propagates the guest's exit
status. An unsupported operation prints the trace and returns 125.
The root is the current directory. The physical loader is /lib/ld.so.1
for both supported interpreter spellings. Arguments, vectors and auxiliary
data must fit in the top stack page. The guest receives a single CPU and
base pages, with no HAT large pages. The uname identity uses the port's
configured hostname unkernel and version wasm64. Use /etc/release for
the PI build ID. Starting a program directly bypasses init and SMF.

### Directory reads and SMF launcher

The read-only UFS path implements openat at AT_FDCWD, stat and lstat,
and both i386 getdents record layouts. For example, run
`node --experimental-wasm-jspi boot/run.mjs /usr/bin/ls /etc/sock2path.d`.
The PI's soconfig reads this directory. Its exit status alone does not
verify networking. The trace counts socket configuration calls rejected
with ENOTSUP until sockfs is available.

The ctfs adapter handles /system/contract/process/template, including
per-LWP activation, clearing and setting terms. A fork records the terms
and a new ID for /system/contract/process/latest. Process members can
read their own contract status, while only the holder can open its control
endpoint. Both psinfo layouts report the contract ID or -1 for no contract.
CTD_FIXED and CTD_ALL use the illumos nvlist implementation for service
identity and template terms. CTD_ALL also includes the active guest PIDs,
creator and auxiliary string. No inherited subcontracts are tracked.
This lets the early-admin method's svcadm identify the requesting service.
Check it in the inspection shell with
`svcs -H -o state,fmri svc:/network/early-admin:default`.

The process bundle retains the last 64 exit and empty events with per-open
cursors, reset, two-phase reads and acknowledgement. Exit events include
the native nvlist PID and wait status. The configd launcher exit is
acknowledged by the stock restarter before it initializes its event port.
Blocked readers can yield to another runnable LWP. Waking them on later
events, enforcing fatal terms, transfer and restart supervision remain
unimplemented.

With descriptors 254 and 255 reserved for the two templates, init
recognizes the smf entry and starts PID 4, /lib/svc/bin/svc.startd.
The daemonizing fork starts PID 5, which redirects descriptors using
/dev/null, then starts /lib/svc/bin/svc.configd as PID 6. A parked server keeps its
VM, LWP state, descriptor references and guest mappings. The bootstrap descriptor
limit is 256. statvfs and fstatvfs support both i386 layouts. fchdir uses the saved
physical UFS path or verifies a volatile directory still names its open
inode. Root service methods can use fchown on RAM files and directories.
The descriptor and stack limits are fixed for i386 and amd64, and core
dumps stay disabled. These calls let kbmd create its volatile directory
and attach its door before waiting for a signal. fstatat accepts absolute paths and AT_FDCWD, with
optional AT_SYMLINK_NOFOLLOW. The _AT_TRIGGER flag used by find has no
side effects on local UFS volumes. Try `find /etc -name release`.
The read-only /etc/mnttab view supplies text and i386 mount entries for
the root boot archive, the lofi device at /usr and the two RAM mounts
as they become available. Mount times use the epoch. Available space
is zero on read-only volumes.

The stock fs-minimal method mounts swap on /tmp and /var/run with the
default tmpfs options, and retains the read-only /var/run/tzsync mapping. The guest RAM
file adapter supplies these mountpoints with distinct device IDs. They
share the kernel heap and node budget. Existing temporary files remain
accessible. Custom mount options, arbitrary mountpoints and unmount are
unsupported. In the init inspection shell, try the following commands.

    svcs -H -o state,fmri svc:/system/filesystem/minimal:default
    mount
    df -k /tmp /var/run
    ls -l /var/run/tzsync

pread and pread64 use independent offsets for regular boot and RAM
files. pwrite and pwrite64 support volatile files, including the
configuration written by imgadm. They leave the shared offset unchanged
and enforce the same per-file limit. Volatile files also support fchmod
for setting permissions before an atomic rename. Root can open a volatile
directory with O_SEARCH for a subsequent sync. Such descriptors cannot
read or write data. Regular volatile files accept O_NONBLOCK on reopen
without changing access rights, so imgadm can reload its configuration.
Boot UFS stays read-only. Try file /sbin/ifconfig /usr/bin/ps to compare executable formats.
sync has no pending writes on these volumes. getrlimit64 reports the stack, descriptor and core limits.
corectl returns ENOTSUP. Reaching the repository executable does not
indicate a working repository or managed services.

Directory reads resume from the start of the containing UFS block and
skip records already returned. The PI test reads all 192 entries in
/lib with 192-byte buffers, crossing the 4096-byte block boundary.

The repository daemon forks PID 7 with a readiness pipe. Each of sixteen
pipe pairs can buffer 1 MiB per direction on demand. Both ends allow reads and
writes, share state across dup and fork, and return EOF after the last
peer closes and the queue drains. Operations that would block return
EAGAIN. When PID 7 parks in door_return, PID 6 reads the readiness
byte, exits successfully and is reaped by svc.startd. The server stays
resident in that worker until execution stops.
The request to raise RLIMIT_NOFILE to 262144 fails at the worker limit.
PID 7 opens /etc/svc/repository.db from the archive read-only.

### Repository integrity check

The stock SQLite 2 library checks the 4,212,736-byte repository in the
reference PI. A fresh x87 stack must have tag word 0xffff. With a zero
tag word, the first integer load produced NaN and SQLite reported a
missing index entry for instance_tbl row 5. The CPU test covers the
first conversion, and the live PI test checks that configd advances
to opening svc_nonpersist.db without creating db_errors.

The bootstrap implements process-owned whole-file locks with the native
i386, native amd64 and i386 large-file flock layouts. A lockf request
relative to the current position works at offset zero for a whole file.
This lets the restarter lock [login records](sessions.md) and allows
syseventd to lock /var/run/syseventd.lock and attach its door.
MODEVENTS accepts registration by the root process that owns the
live /var/run/sysevent_door attachment. Revocation or detach ends
registration. The flush has no pending records because the kernel
has no event producers. The i386 launcher handles the daemon's SIGUSR1
when it enters waitid. Delivery is limited to a child notifying its
same-user parent with an installed handler. Check service startup with
`svcs -H -o state,fmri svc:/system/sysevent:default`.

Root can create nested service directories on the mounted /var/run.
Lookup checks every parent and rejects dot components. The usual path
length and tmpfs node limits apply. Both legacy zone and ZFS subscribers
open syseventd_channel through `modctl(MODEVENTS, MODEVENTS_REGISTER_EVENT)`.
The worker reserves one of 100 slots per open by root. On bind it returns
a positive ID for the callback door under /var/run/sysevent_channels/syseventd_channel.
Only the opening process can unbind or close the handle. Exit releases
its remaining slots.

Run `/usr/sbin/sysevent -rj EC_zone` before the alternate-root
`zonecfg` commands above. The watcher prints a JSON ready record.
A successful create and edit produce ESC_zone_config_create and
ESC_zone_config_sync with the zone name, timestamp and publisher PID.
The kernel forwards validated libzonecfg posts directly to one
subscriber for all EC_zone subclasses. Its door enqueues the event
and wakes a separate handler thread. The worker runs that thread before
acknowledging the post. Restart the session to clear the watcher.

A separate watcher can run alongside EC_zone. Start it with
`/usr/sbin/sysevent -rj EC_zfs ESC_ZFS_history_event`.
A successful `zfs create` or `zfs clone` emits a best-effort history
record with the pool, dataset name, operation and timestamp. The
browser bridge posts the event after the ZFS operation commits.
Failed creates and other operations, including snapshots, renames
and receives, do not emit events. Use `ZFS_HISTORY=1 ZONECFG=1`
with the test below to exercise both subscribers on an empty disk.

Each class supports one listener. This path bypasses the syseventd
publisher cache. General publisher registration and replay remain unsupported.
A configuration event does not indicate that a zone has started.
Use `ZONECFG=1 PI=/path/to/boot_archive python3 tests/zones.py` to
verify the two events and the saved configuration after restart.

The separate /dev/sysevent interface lets root open the global zone's
`com.sun:zones:status` channel and create up to 15 temporary names with
EVCH_CREAT. Bindings follow the open file description through dup and
fork. The last close removes a temporary channel. SEV_CHANNAMES returns
the live names and SEV_CHANDATA reports binding counts, creation
time and the active subscriber, if any.

Run `/usr/sbin/sysevent -rj -c com.sun:zones:status` in a disposable
shell. It prints a ready record and waits as a door server. Run
`ps -ef` to see the process. The worker supports one subscriber per
channel, matching all classes or one exact class. SEV_PUBLISH checks
the event layout and unpacks any attributes before switching to the
subscriber's door. The publisher waits for the callback to return.
An unavailable server returns EAGAIN. Events without a matching
subscriber are discarded. Unsubscribe, door revocation or last close
of the subscribing file description releases the subscription.

`tests/evchannel.test.mjs` issues two test publications through the
ioctl interface and verifies JSON emitted by the stock guest command.
There are no native zone lifecycle events yet. Class patterns,
persistent subscriptions, queued delivery and replay remain unsupported.
Restart the session to clear a parked watcher.

On the reference PI, Run init reaches the online single-user milestone.
Use `svcs -xv svc:/milestone/single-user:default` in the inspection shell.
This status comes from the SMF repository. Some services still enter
maintenance. The cron method creates its FIFO and cron reads the root
crontab. Its log at /var/cron/log lives in a root-only volatile overlay.
Check with `svcs -H -o state,fmri svc:/system/cron:default` and
`cat /var/cron/log`. A detached single-threaded daemon can wait in
pollsys(2) on one FIFO with a temporary signal mask. The worker checks
for readiness, pending signals and deadlines when it dispatches the
foreground process or waits for shell input. The test sends two refresh
records to the stock daemon and checks both log entries. This does not
establish unattended job execution or a multi-user login.

A door service can also leave its main thread waiting on a semaphore
when a door-return thread is ready to serve clients. Check the service
with `svcs -H -o state,fmri svc:/system/hotplug:default`. The stock
`hotplug list` client reaches hotplugd and reports no connections.
The worker has no emulated hotplug hardware.

The i386 runtime supports querying and disarming ITIMER_REAL. A detached
single-threaded session leader with a signal handler can arm a one-shot
timer and pause. The [timer tests](TIMERS.md) advance the guest clock
through the sendmail queue runner's first 15-minute alarm and verify
that it re-arms the timer. This test sends no mail. Run
`/usr/lib/smtp/sendmail/sendmail -bt </dev/null` for address test mode.
Rebuilding aliases still fails because /etc/mail is read-only.

Named FIFOs use shared, bounded volatile pipe queues for /tmp, mounted
/var/run and the root-only /etc/cron.d/FIFO. Unlink detaches a name
without redirecting live descriptors. Opening both directions works.
A blocking open that needs its first peer returns EAGAIN. Nonblocking
writers without readers get ENXIO. There are 16 live FIFO queues and
1 MiB per queue, allocated as needed. For an interactive test, run

    mkfifo /tmp/q
    exec 4<>/tmp/q
    print -u4 hello
    read -u4 word
    print "$word"
    exec 4>&-
    rm /tmp/q

Run the pipe tests with PI set and
`node --experimental-wasm-jspi --test tests/pipes.test.mjs`.

The inspection shell can check the completed manifest import with
`svcs -H -o state,fmri svc:/system/manifest-import:default`. Conflicting requests return EAGAIN, including blocking
requests. Range locks are unsupported. SQLite can create temporary files
with O_NOFOLLOW in the volatile directory and append diagnostics.
File calls collapse repeated slashes, including the double slash in
svc.startd method log names.
Writes go directly to memory. fdsync does not provide persistence.
The browser caches up to 512 immutable archive chunks of 64 KiB for
random I/O. The trace distinguishes unhandled calls from the execution
limits of 2,097,152 dispatches and ten billion instructions between inputs.
The /sbin/init trace allows 4,194,304 dispatches and 12 billion
instructions. The offline trace stops for inspection before one program
would spend more than ten seconds asleep in /dev/poll without runnable
peers. This is a cumulative limit per exec, separate from the browser
watchdog. The trace reports the waiting executable. The guest receives
no fabricated response and the inspection shell uses ordinary command limits.

The Rust test image gets past the sendmail-client queue runner and reaches
/usr/vm/sbin/metadata. Its main thread can now park while another
thread waits indefinitely on the guest TCP event stream. That keeps
the subscription open when boot reaches the [console login prompt](sessions.md#console-login).
The offline preview pauses at the terminal monitor's input poll. Choose
**Inspect boot in Korn shell** to check service state and the listener count.

    svcs -H -o state,fmri svc:/system/smartdc/metadata:default
    /usr/vm/sbin/vminfo status
    svcs -H -o state,fmri svc:/system/smartdc/vminfod:default
    /usr/vm/sbin/vminfo ping
    vmadm list

The ping and inventory requests check the loopback HTTP service.
A live subscription does not verify per-zone metadata delivery. Native
zone creation and full multi-user startup remain unfinished.

A command can earn up to 128 extra windows, each
requiring at least 4 MiB of new ZFS receive data. Of those windows, up to
four can instead be earned by consuming 64 MiB of new TCP data or reading
64 MiB of a staged image file. Staged reads count once per open file
description from the beginning of a contiguous file in /var/tmp. A dup
or rewind shares the same high-water mark. Sparse holes, positional reads,
writes, peeks and failed reads earn no credit.
The counters restart with each new command.
The Console retains startup steps while Trace displays the latest
progress update until the full trace is available. The browser reports
progress every 4096 completed door calls and stops
the boot worker after 60 seconds without progress. Start shell can
interrupt a long service graph traversal and launches a fresh worker.

The gethrvtime fast trap returns per-LWP elapsed nanoseconds inside kwemu.
It excludes kernel work and parked intervals but can include time the host
deschedules the worker. After creating the nonpersistent database, the
guest copies the read-only repository into the volatile checkpoint file.
The PI test compares the resulting boot backup with a separate UFS reader.
The worker generates the privilege tables with illumos privs.awk and
uses priv_fillset for the global zone privilege limit. These queries let
libc size its user credential buffers. Privilege enforcement is incomplete.

### Writable SMF repository

Use **Run init** and then **Inspect boot in Korn shell**. The quick standalone
shell skips service startup. Try these commands one at a time.

    svccfg -s system/filesystem/root:default setprop general/guestcheck = astring: foreground
    svcprop -c -p general/guestcheck system/filesystem/root:default
    svccfg -s system/filesystem/root:default delprop general/guestcheck
    svcs -xv

The readback prints `foreground`. The stock `svc.configd` handles the
transactions through its repository door. `svcs -xv` lists services that
still need attention. The inspector runs alongside the resident repository
daemon after startup has stopped. Service restarts still require further boot progress.

On the root remount request from `fs-root`, the worker copies
`/etc/svc/repository.db` into a private RAM file. Open descriptions keep
their original UFS data. New opens use the writable copy. SQLite can now
create its rollback journal and use i386 `F_FREESP64` to truncate to an
absolute file size. The daemon converts its checkpoint into a timestamped
backup, accessible through the relative link `/etc/svc/repository-boot`.
Only that link and backup siblings, the database and its journal are
writable in the archive's `/etc/svc` directory. Direct path lookups see
new files. UFS directory listings still show the archive entries.
The source image is unchanged and restart discards the edits even with
the optional data disk attached.

### Optional persistent data disk

Open **Settings → Storage**, select **Attach the 4 GiB raw disk** and reboot
with a trusted boot image. The guest can read and overwrite this entire
disk. The disk persists in the current browser profile on this origin.
After reloading the page or switching images, opt in again to reattach it.
A second tab or an unavailable OPFS starts without the disk and shows a
warning. The UFS boot archive stays read-only.

    ls -l /dev/dsk /dev/rdsk

The two whole-disk nodes c0t0d0 share one sparse disk. The host uses
Unkernel's MIT-licensed OpfsDisk from the pinned checkout, stored under
kwdisk/smartos-data-v1. The browser charges for extent files as they
grow. The 4 GiB capacity is not reserved and site data can be evicted.
Every acknowledged write has passed a flush. The device also handles
fsync, DKIOCFLUSHWRITECACHE, media information and 64-bit offsets.
A blank raw disk can also hold a [persistent /zones](ZPL.md) created
by `zpool create zones c0t0d0`. Choose one use for each disk. Raw writes
can destroy a pool. Pool creation refuses allocated disks even with
`-f`. On restart a read-only probe checks for the browser pool before
activating it. Unrecognized data stays available through the disk nodes.
Run `RAW=1 PI=/path/to/boot_archive python3 tests/zones.py` to check this path.

Run `make site`, then `PI=/path/to/boot_archive python3 tests/storage.py`
with Playwright installed. Repeat with `BROWSER=webkit`. These tests
use a disposable browser profile, write past 2 GiB, check exclusive
access and read the data back after restarting both guest and browser.

### Disk backup and recovery

Settings → Storage reports estimated site usage and quota, including
saved images. To export, first uncheck the disk and reboot to release
it. Select it again in Storage without rebooting and click **Export
selected disk**. The guest and other tabs cannot use it during export.
Use **Import a copy** only with a trusted backup. It writes to a new,
independent recovery disk. Choose the recovery disk and reboot to use it.
On the next visit reselect it explicitly. No original disk is replaced.

The local `.smdisk` file contains an eight-byte disk type, Unkernel's
uncompressed sparse image and the 64-character block digest used by the
boot cache. Checksums detect corruption, not the source of a backup.
The importer validates sizes and sorted indices before writing batches of
at most 1 MiB. Only complete OPFS headers are offered for recovery.
Interrupted imports may leave unused browser data. Each recovery copy
takes more space and there is currently no individual delete control.

Run `PI=/path/to/boot_archive python3 tests/backup.py` after `make site`
for an export above 2 GiB, busy-disk refusal, corruption, an interrupted
import and independent writes to a restored copy. tests/storage.py checks
competing tabs and tests/disk.test.mjs checks quota failure on flush.

A new disk starts with generation zero and no data extents. The first
write advances the generation before it creates the first extent. If a
restart finds that generation change with no extents, the browser leaves
the disk detached. It also refuses incomplete headers, unexpected files,
noncanonical extent names and invalid extent sizes. This protects both
attachment and export from treating an unfamiliar layout as a blank disk.
The check cannot detect every missing block on a partially populated
disk. Use a verified backup for recovery.
Run `python3 tests/disk-layout.py` after `make site` to exercise these
cases in a disposable browser profile.

### Writable ZFS volume

With the January 1 test image, choose **Settings → Storage → Attach a
separate 4 GiB ZFS disk** and start or reboot the shell. On a new disk try

    zvolctl create
    zvolctl write 0 hello
    zvolctl read 0 5
    zdb -l /dev/dsk/c0t0d0

Wait for the prompt after each command. Reattach after reloading to read
the same bytes. Skip creation on subsequent starts. Use `zvolctl snapshot first`,
`zvolctl snapshots` and `zvolctl read 0 5 first` to keep and read a
[snapshot](ZFS.md#volume-snapshots). The helper exports
the pool between commands. The [64 MiB volume](ZFS.md) is independent of
the raw disk. It does not mount /zones or enable image import or VM creation.

### ZFS control device

The standalone shell runs the platform image's own utilities. Try these
commands with the data disk enabled.

    zpool status
    zpool list
    zfs list
    zpool create -n zones c0t0d0

On a blank disk the first three commands report an empty namespace.
The last command is a dry run. With either blank browser disk attached,
use the [stock create command](ZFS.md#create-a-pool-on-a-new-zfs-disk)
to create the pool and [mount its root](ZPL.md).

    zpool create zones c0t0d0
    echo hello > /zones/note
    cat /zones/note

Reattach the same disk on restart. Do not repeat creation. To test a
fresh disk and cold restart with Playwright, run `PI=/path/to/boot_archive
python3 tests/zones.py` after `make site`. The test uses a disposable profile.

The bootstrap initializes the SPA namespace lock and AVL tree. The
`/dev/zfs` control node calls the illumos `zfs_ioc_pool_configs` handler,
including its generation cookie and native nvlist packing. The attached disk routes creation and supported pool
and dataset queries to an isolated guest libzpool instance. Unsupported
ioctls return ENOTSUP. The disk checks also query swap usage through
`A_SWAPCTL/SC_GETNSWP`. The guest has no swap devices. The writable helper runs
the DMU, ARC, transaction groups and vdev I/O in guest userland.

### Compressed userland volume

The PI's lofiadm can map /usr.lgz via /dev/lofictl and LOFI_MAP_FILE.
The worker exposes one read-only block device at /devices/pseudo/lofi@1:disk.
It reads the big-endian lofi index and decompresses 128 KiB segments
on demand with illumos zmod and its bundled zlib. The [cache](PERFORMANCE.md)
retains 16 decoded segments (2 MiB). The block reader follows indirect
blocks in the outer boot UFS. The volume size comes from the index and
can differ between platform releases.
It accepts the gzip format in this PI, up to 8192 index entries. Alternate
files, encryption, partition labels and unmapping are unsupported.

### Guest statistics

Run `sysinfo` for JSON, `sysinfo -p` for shell variables, `sysinfo -f`
to refresh or `sysinfo -u` to update both caches in /tmp silently.
The browser test image keeps SmartOS option parsing, formatters and cache
handling. Its [collector](tools/sysinfo-browser.sh) reads /etc/release,
isainfo, psrinfo, kstat, pagesize and the attached disk's size. It reports
no VM or bhyve support. Firmware IDs, UUID and physical NICs remain empty.
The official and local images use their own scripts and may print hardware
or service warnings. Download the updated test image for the new probes.

To reproduce the derived UFS, unpack the single boot_archive from the
[original locked Rust test build](https://us-central.manta.mnx.io/nick.wilkens@mnxsolutions.com/public/try-smartos/experimental/smartos-browser-only-rust-tools-20270101-59680bf107b2.tgz)
and run `python3 tools/browser-image.py boot_archive browser.tgz`.
The tool accepts only that exact source digest. It edits the script inside
lofi segment 598 of /usr.lgz, keeps the UFS size unchanged and writes
a new gzip-compressed USTAR with the original platform directory layout.
It never writes to the input. Compression library versions can change the
bytes, so regenerate the pins in rust-image.mjs when repacking.
`SMARTOS_BROWSER_IMAGE=1 PI=/path/to/unpacked/boot_archive make test-jit` checks the cache. The Playwright
test in tests/demo.py checks cold startup from the public image.

The read-only /dev/kstat adapter supports i386 and amd64 chain discovery and
snapshots for the session's utmpx boot time (`unix:0:system_misc:boot_time`),
the boot heap (`unix:0:system_pages:physmem`), guest zone
(`zones:0:global:zonename`) and boot CPU (`cpu_info:0:cpu_info0`).
`psrinfo -v` reports CPU 0’s state and startup time. The i86pc ABI calls
the processor type `i386` for both 32-bit and 64-bit processes. No fixed
clock rate is available. CPU state changes are unsupported.

`sysconfig` reports the kernel heap in physical pages, one supported
kernel CPU and a maximum CPU ID of zero. `pset_info(PS_MYID)` and
`pset_info(PS_NONE)` read that CPU from the default partition. This lets
the amd64 vminfod runtime start its file watcher. There are no private
sets for `psrset -i` to enumerate. Both IDs also work with
`pset_getloadavg`. The default partition shares the worker's measured
kwemu activity with `getloadavg`, including idle decay. This measures
time executing guest code and does not count queued threads. The stock [ZFS label reader](ZFS.md)
can now inspect the attached disk. `iostat` and `vmstat` finish their
resource probes and stop at `pset_assign(PS_QUERY)`. The bootstrap lacks full CPU and VM
statistics, per-zone resource counters and additional zones.

### Global zone CPU shares

The guest exposes zone.cpu-shares through rctlsys. The privileged value
starts at one share, and the fixed system ceiling is 65535. The kernel
stores the count on the global zone, visible to all guest processes.
Replacing the allocation requires the effective SYS_RESOURCE privilege.
There are no other zones competing for fair-share scheduling yet.
Run the stock rctladm to list the policy and save /etc/rctladm.conf in
session RAM. The archive stays unchanged. The stock prctl still cannot
control a second process through /proc, so the resource-mgmt start
method reports a failure and init proceeds to other service methods.

### Datalink management

The early global zone implements zone_list and ZONE_ATTR_STATUS.
dlmgmtd creates /etc/svc/volatile/dladm, sets mode and ownership and
attaches dlmgmt_door. /dev/dld implements DLDIOC_DOORSERVER with an
owner-checked reference to this door. Other control calls return ENOTSUP.
There are no MAC providers. A daemon paused after its door LWP sleeps can
release its launcher and serve requests on the saved LWP. The PI's
svc-dlmgmtd method exits successfully. This does not establish IP connectivity.

When an amd64 daemon blocks in sigsuspend with a parked door thread, the
launcher resumes and that thread remains available. Client arguments,
server stack frames and replies use the proper i386 or amd64 layout for
each peer. Data and descriptor pointers must fit the guest's low address
space. The stock kbmd method now reaches online. Verify in the inspector
with `svcs -H -o state,fmri svc:/system/kbmd:default`. This tests startup
only. Hardware token operations and full signal delivery are unverified.

### Service method credentials

On the reference PI, svc.startd forks the filesystem root method.
Its child executes /sbin/sh and reads /lib/svc/method/fs-root and the
SMF include files. The stock script calls the UFS mount helper and
lofiadm. Root remount enables the repository overlay. The archive still
reports a read-only UFS, and mount can warn about unsupported logging
options. The read-only /usr
mount succeeds and the script launches /usr/sbin/devfsadm. The
worker switches UFS devices at /usr, discarding cached inode numbers
on crossings. Launched directly without locale settings, fs-root
completes with status 0.
The worker reports an unlabeled system and both amd64 and i386 user ABIs.
devfsadm reports failed policy and driver updates because no drivers
are registered with the early kernel DDI. Existing descriptors retain their original device.
Start shell opens a fresh standalone session without SMF. Each child inherits
a private copy of the bootstrap credential and up to 64 supplementary
groups. Door servers see the calling process's groups. The adapter
supports setgroups, getgroups, setuid, setgid and matching real and
effective IDs in setreuid and setregid. A process with proc_setid can
change all three IDs. The launcher for ipmgmtd switches to netadm,
reduces its permitted set and clears its limit and inheritable sets.
Guest processes can only shrink the latter two sets. The same guest
credentials supply door requests. The early file
and device adapters lack full access checks. The worker uses the illumos psecflags defaults and accepts
self-targeted requests only if they leave those defaults intact. Other
identity or security policy changes return ENOTSUP. Task IDs inherit
across fork and can be replaced within project 0. TASK_FINAL prevents
further replacement. Task accounting and project changes are absent. This bootstrap
worker does not isolate services from one another.

### Repository door

The reference daemon creates its public door, sets the request size
limits and attaches it to /etc/svc/volatile/repository_door via namefs.
It writes the ready byte and waits for signals. The door server reaches
door_return. A 512 MiB anonymous arena in the live worker accommodates
the extra thread stacks for per-instance SMF event queues. The worker permits up
to 256 door objects. The isolated loader probe retains 4 MiB.
A synchronous call transfers the worker between the client and the
resident server. The server resumes at the i386 libc door trampoline
with the actual request and caller credentials. The guest returns a
session door to libscf, which then uses it for repository operations.
The trace counts completed transports, including protocol error replies.
Anonymous reservations survive the launcher until the last inheriting
VM releases them. The worker reports kernel auditing disabled.

One additional call may sleep while a peer uses another server LWP.
The worker preserves both request contexts and delivers each response
to its own client buffer. The pending reply is delivered on return to
that client process. On the reference PI the restarter registers for
repository changes, leaves the listener blocked and continues startup.
Requests have no descriptors. Replies can
transfer one door and must fit in the client's buffer. Payloads are
limited to 64 KiB. Unref notifications, nested calls, private pools
and signal wakeups remain unavailable.

### Startup event ports

After consuming the launcher exit, svc.startd creates a port for its
wait thread. Up to eight ports accept 32 FIFO user events each. Inherited
descriptors share the queue. GET supports immediate delivery and zero
timeout polls. An empty blocking read can yield to a peer LWP. A send
from the same process wakes one reader, and final close wakes local
waiters with EBADF. GETN with a minimum of one can also block until
a peer makes a watched pipe ready. At cooperative switches the kernel
collects one-shot pipe events for local waiters. Cross-process wakeups,
positive timeouts and other FD types remain unavailable. With the wait
thread asleep, svc.startd can traverse the service graph. The graph
includes delegated restarters that require sysevent delivery. The guest
creates /etc/svc/volatile/startd.ready after registering its repository
notification filter. Service readiness still requires independent verification. Consuming a pending park permit
also yields to a runnable peer so libc retry loops cannot starve it.

The i386 `PORT_SOURCE_FILE` adapter supports up to 64 one-shot watches per
guest on the mounted `/tmp` directory and its immediate RAM-backed regular
files. A directory watch reports entry creation, removal and rename.
File watches support `FILE_MODIFIED` and `FILE_TRUNC`, plus deletion and
both sides of replacement. A nonzero, stale mtime triggers a modification
at association. Existing RAM timestamps have one-second resolution.
The owner receives the original object pointer and cookie at its next
cooperative turn, including when another process made the change.
Other paths, masks and 64-bit file associations return `ENOTSUP`.

The `stock fswatcher` test runs the PI's `fs-minimal` method, pipes commands
to `/usr/vm/sbin/fswatcher -jr` and checks its JSON events while another
process creates, modifies, replaces and removes `/tmp/.sysinfo.json`.
It verifies the watcher's rearming and final status independently of
vminfod startup.

Timed LWP park uses the guest's relative i386 timespec and a monotonic
deadline. A peer can unpark the caller early. The scheduler copies out
the residual time and reports ETIME once on expiry. If no peer is ready,
the worker yields through JSPI until the first park deadline. Scheduling
is cooperative. The reference svc.startd opens the attached repository
door from scf_handle_bind after starting the wait thread.
