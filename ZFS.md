# ZFS in the SmartOS worker

## Writable volume in the January 1 browser image

In Settings → Storage select the separate ZFS disk and start the shell.
The guest sees one sparse 4 GiB file vdev on /dev/dsk/c0t0d0. Its browser
directory is kwdisk/smartos-zvol-v1. Only attach trusted images. Raw disk
writes can damage the pool and clearing site data removes it.

    zvolctl create
    zvolctl write 8189 SmartOS
    zvolctl read 8189 7
    zdb -l /dev/dsk/c0t0d0

Creation requires a dedicated disk with zero extents and no writes this
session. It creates the pool zones and the 64 MiB volume zones/browser.
Subsequent commands import the pool from its label, check the layout and
volume size, and access the data object by decimal byte offset. Reads take
a byte count. Writes take a text argument. Each operation accepts 1–8192
bytes within the volume. Writes wait for transaction group sync. Successful
commands export the pool before returning. Wait for the shell prompt before
closing the tab. This exposes volume bytes only. There is no mounted ZFS
filesystem, persistent kernel pool or support for zone datasets.

The build uses Clang and ld.lld to link the amd64 helper in zvol/ against
temporary import libraries. Only the helper is embedded in the worker.
The guest loader resolves its imports from the image, including libzpool.
The helper limits fixed-size worker queues to four threads per queue and
uses a 128 KiB default stack for threads without explicit stack sizes.

After `make site`, run the Playwright persistence test with a disposable
browser profile. It writes across an 8 KiB block boundary, checks all four
labels, relaunches the browser, reads back the bytes and checks that
recreation and out-of-bounds writes fail without changing the data.

    ZVOL=1 PI=/path/to/boot_archive python3 tests/storage.py

## Thread support

The PI carries illumos libzpool. Its userland task queues need the LWP
condition and mutex syscalls even when the guest has a single CPU.

The worker schedules private condition waits, signals and broadcasts
within each address space. It releases a contended mutex by handing it
to the next sleeping LWP before resuming that LWP. A condition wait
releases the mutex and libc reacquires it after returning. The scheduler
checks relative timeouts at cooperative switches. These waits require a
runnable peer. Process-shared locks, priority protocols, robust mutexes,
timed mutex locks and condition waits using the schedctl parking flag
remain unsupported. The schedctl mapping sits above the shared object
range so that anonymous thread stacks cannot collide with it.

Run the focused tests with a trusted, unpacked platform archive.

    make all
    PI=/path/to/boot_archive node --experimental-wasm-jspi --test tests/lwp-sync.test.mjs

These primitives support running the library inside a guest process.
The kernel control device still rejects writes to the pool namespace.

## Inspect labels without writing the data disk

Attach a disk in Storage, start the shell and run the PI's own label reader.

    zdb -l /dev/dsk/c0t0d0
    print $?

On an empty disk, zdb reports that it could not unpack labels 0 through 3
and exits with status 2. The guest initial stack is 2 MiB so that zdb can
keep four 256 KiB label buffers on it along with its other local state.
The bootstrap allocates this stack from the guest page table on every
exec. The configured kernel heap size is independent.

    PI=/path/to/boot_archive node --experimental-wasm-jspi --test tests/zdb.test.mjs
