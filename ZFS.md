# ZFS in the SmartOS worker

## Create a pool on a new ZFS disk

Attach either the raw disk or the separate ZFS disk in Storage. On a fresh disk, the stock
SmartOS pool utility can create the single pool `zones`. To leave its
root unmounted, run

    zpool create -m none zones c0t0d0
    zpool status
    zfs list
    zfs get version,mountpoint zones

Use `zpool create zones c0t0d0` for the [writable mount at /zones](ZPL.md).
Pool creation and the subsequent mount are distinct operations. If the
mount fails, check `zpool status` before retrying. This path creates only
the root filesystem. The separate volume workflow below requires its
own blank disk.

The guest passes the stock command's native nvlist through
`ZFS_IOC_POOL_CREATE`. A separate guest instance validates the single
device and supported properties before calling illumos `spa_create`.
The guest's libzpool file vdev points to the same browser disk. The
default feature flags are passed through. Only the default mountpoint
and `-m none` are supported. Nonempty disks, extra devices,
other pool names and unsupported properties are refused, even with
`-f`. No existing pool is reformatted or upgraded.

Userland libzpool omits the kernel hook that initializes the root
filesystem. Immediately after pool creation a DMU sync task initializes
the root as ZPL version 2 using illumos znode, directory ZAP and ACL
definitions. The guest verifies the root with `zfs_obj_to_stats` and
`zfs_obj_to_path`. This uses the fixed-size legacy znode format and
does not enable FUIDs or modern system attributes on the root.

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
a byte count. Use `write` for text or `load` for a guest file. Each
operation accepts 1 byte to 1 MiB within the volume. Writes wait for transaction group sync. Successful
commands export the pool before returning. Wait for the shell prompt before
closing the tab. This exposes volume bytes only. There is no mounted ZFS
filesystem, persistent kernel pool or support for zone datasets.

## Inspect the imported pool

After creating or reopening a dedicated ZFS disk, use the stock SmartOS
commands to inspect it.

    zpool status
    zpool list
    zpool get readonly zones

When reopening a disk the first query starts an isolated amd64 helper with read-only access
to the same disk. It imports the existing pool with illumos libzpool.
The worker routes read-only pool and dataset requests on /dev/zfs to
that live import.
The guest utilities format the real configuration, statistics and pool
properties. A blank or detached disk still shows no pools. A disk with
unrecognized content returns an I/O error and remains untouched.

For mounted filesystems the worker switches to a read-write import
after verifying the browser root. File writes sync before returning.
The worker exports the active pool before direct device access.

For volume-only disks the query helper receives only a read callback. It shuts down before a
write reaches the disk. The next query reopens the pool so allocation
figures reflect new writes. This is why the pool shows readonly=on even
while zvolctl can write a volume. The inspector accepts a single file
vdev and up to 64 KiB of native nvlist data per response. The worker
still has no writable kernel SPA. Pool mutations
such as upgrades, scrubs and export are unsupported.

## Query a named volume

Use an explicit dataset name with the stock `zfs` utility. These commands
read the object set, volume properties and snapshot cursors from the
imported pool.

    zfs list zones/browser
    zfs get volsize,volblocksize zones/browser
    zfs list -r -t all zones/browser

After running the snapshot and clone examples below, inspect both ends
of the relationship.

    zfs list -o name,type,origin zones/browser zones/browser-dev
    zfs get clones zones/browser@first

New pools expose the root filesystem through `zfs list`. Existing
volume-only pools retain their original uninitialized root object set
(`DMU_OST_NONE`). For those pools use the named volume queries above.
Use `zfs create zones/test` on a new pool to create a direct child
filesystem. See [child filesystems](ZPL.md#child-filesystems) for mount
behavior and limits. Changing properties with `zfs set` remains unsupported.

## Saving guest files

On a disposable volume, save a binary file from the guest. Record the
byte count from `wc` and the starting offset. The helper writes the
file bytes directly to the volume in a single DMU transaction. It stores
no filename, byte count or other metadata. Overlapping writes replace
earlier data. A shorter write leaves bytes beyond its end untouched.

    wc -c /usr/bin/cmp
    zvolctl load 65536 /usr/bin/cmp

After reopening the same disk, read the saved bytes into a new file in
the guest's temporary directory. This example computes the length from
the unchanged boot image. Redirect binary output to a file.

    count=$(wc -c < /usr/bin/cmp)
    zvolctl read 65536 $count > /tmp/restored
    cmp /usr/bin/cmp /tmp/restored && echo match

`load` checks the input size and reads it completely before importing
the pool. Use a seekable file of at most 1 MiB. A missing, empty or
oversized input leaves the disk untouched. You can also save a standard
tar archive made with the guest's `pax -wf /tmp/backup.tar note other`.
Use `wc -c /tmp/backup.tar` to record its length. After restoring the
archive, inspect it with `tar tf /tmp/restored`. Files in `/tmp` remain
temporary until explicitly copied to the volume.

## Volume snapshots

On an existing ZFS disk, reattach it in Storage and skip `zvolctl create`.
Run `zvolctl snapshots` to list the snapshot names for `zones/browser`.
An empty list is normal on a disk created before snapshot support. The
helper imports the existing pool and preserves the live volume. No migration
is required. Always use a disposable disk for the write example below.

    zvolctl write 8189 SmartOS
    zvolctl snapshot first
    zvolctl write 8189 browser
    zvolctl snapshots
    zvolctl read 8189 7 first
    zvolctl read 8189 7

The named read returns `SmartOS` from the read-only ZFS snapshot
`zones/browser@first`. The last read returns `browser` from the live
volume. Both survive closing and reopening the browser with the same
profile and origin, subject to browser storage limits. Use a new snapshot
name each time. The helper rejects duplicate names and accepts only a
single ZFS snapshot component. Snapshots retain old blocks as the volume
changes. There is no snapshot deletion or rollback command yet. The
stock `zfs list -r -t snapshot zones/browser` command shows them too.

## Writable volume clones

Once `first` exists, copy its initial contents into a writable ZFS clone
and inspect its origin. These commands use the snapshot example above.

    zvolctl clone first dev
    zvolctl clones
    zvolctl -c dev read 8189 7
    zvolctl -c dev write 8189 changed
    zvolctl -c dev read 8189 7
    zvolctl read 8189 7 first
    zvolctl read 8189 7

The first read returns `SmartOS`. After the write, the clone contains
`changed`, the snapshot still contains `SmartOS` and the live volume
contains `browser`. Reattach the same disk to access them after restart.
`-c` selects a clone for one read, write or load. Existing disks need no
migration. The helper rejects a missing snapshot, duplicate destination
or a name that is not a single ZFS component.

The image's libzpool runs `dmu_objset_clone` to create `zones/browser-dev`
from `zones/browser@first`. Blocks are shared until changed. Listing
prints each short name and origin separated by a tab. The helper checks
the volume type, size and origin before operating on a clone. Clones
retain their origin snapshot, consume storage as they diverge and cannot
yet be removed with this helper. They are raw ZFS volumes.

## Build and test

The build uses Clang and ld.lld to link the amd64 helper in zvol/ against
temporary import libraries. Only the helper is embedded in the worker.
The guest loader resolves its imports from the image, including libzpool.
The helper limits fixed-size worker queues to four threads per queue and
uses a 128 KiB default stack for threads without explicit stack sizes.

After `make site`, run the Playwright persistence test with a disposable
browser profile. It writes across an 8 KiB block boundary, checks all four
labels, takes two snapshots, modifies a clone and relaunches the
browser. It checks the clone's origin and verifies the independent clone,
both snapshots and the live bytes after duplicate creation attempts and
an out-of-bounds write. The test checks stock zpool output, verifies
that allocation increases after a binary write and compares the exact
allocation after a cold browser restart. It also verifies the live volume
size, block size, snapshot names and origin of the clone through `zfs`.

For a shorter stock pool creation and restart test use `POOL_CREATE=1`
instead of `ZVOL=1`. The full run includes both workflows on separate disks.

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
