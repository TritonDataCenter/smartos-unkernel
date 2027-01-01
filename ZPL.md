# Mounted pool root

Select either disk in Storage and restart the guest. On an empty disk run

```sh
zpool create zones c0t0d0
cd /zones
umask 077
print first >file
print second >>file
ls -la
cat file
df -k /zones
```

The unmodified SmartOS utilities create and mount the pool. The shell reads and writes real ZPL regular files on its root dataset. Opening the same disk in a new session restores that mount. Creation with `-m none` leaves the dataset unmounted.

File creation applies the guest umask. Each mutation waits for its transaction group to sync. A resident read-write libzpool session handles subsequent queries and writes. The worker exports it before direct disk access. The isolated writer can grow its process heap to 208 MiB within its existing 288 MiB user address-space budget. The extra space is allocated on demand during a large receive. Other processes retain the 32 MiB limit. Root can use `fchmod` on regular, root-owned files with trivial legacy ACLs. This updates the mode, ACL and change time before Rust imgadm syncs and renames its staged manifest. Special mode bits, general attribute changes, executable mappings and arbitrary pool layouts remain unsupported.

Leave the directory and close its files before running `zfs unmount zones`. The guest rejects unmounts with active references. Use `zfs mount zones` for a normal remount or `zfs mount -o ro zones` for read-only access. Check `/etc/mnttab` for the active mode. The read-only mount option lasts for the current mount. The guest enforces file mode bits when a process drops root credentials. The read-only import checks that the ZPL v2 root carries the browser property `org.triton:browser=1` before enabling automatic read-write access.

## Child filesystems

Run the following on the mounted pool.

```sh
zfs create zones/test
print child > /zones/test/note
zfs list -r -o name,type,mounted,mountpoint zones
df -k /zones/test
zfs unmount zones/test
zfs mount zones/test
cat /zones/test/note
```

Each direct child uses its own native ZPL v2 object set. A child mount covers an empty directory on the pool root. Writes use the selected dataset, so the same filename on the root and on a child can hold different contents. Restart restores the mounted root and its direct children with default mountpoints.

Use `zfs create -o mountpoint=none zones/archive` to create an unmounted child. A child of an unmounted `-m none` root inherits that setting. To request a quota and choose when to mount, run the following commands.

    zfs create -o canmount=noauto -o quota=1G zones/stage
    zfs get canmount,quota,mounted zones/stage
    zfs mount zones/stage

The quota uses the guest's native ZFS space accounting. If setting it fails,
the helper tries to destroy only the filesystem it just created. Creation
and quota assignment are separate transactions. Reopening the disk skips
automatic mounts for these manual children. Other creation properties,
volumes and nested datasets are unsupported. The worker can mount up to 16 direct children. Leave a child and close its files before unmounting it. A busy unmount
in the standalone shell can also print NFS service warnings because
the service manager is offline there.

After `make site`, run `PI=/path/to/boot_archive python3 tests/zones.py` to verify mounted child files, unmount, remount and a cold browser restart on a disposable disk.

## Managing files and directories

The pool root and each mounted child support nested directories. For example, run these commands after creating `zones/test`.

```sh
mkdir -p /zones/test/inbox/work
cd /zones/test/inbox
print draft >work/note
mv work/note saved
cat saved
rm saved
rmdir work
```

The guest supports regular file hard links through link and linkat on the same writable dataset. For example, run `ln /zones/file /zones/alias` and compare the inode and link counts with `ls -li /zones/file /zones/alias`. Creating the directory entry and incrementing the znode link count share a DMU transaction. Unlink or rename over one name preserves the file under its other names. Only removing the last name frees the file object. Directory hard links and links across datasets are rejected.

Renaming within a dataset updates both directory entries in one transaction. A rename across datasets returns `EXDEV`. The guest rejects removal or replacement of nonempty directories and mounted filesystems. Close open descriptors and leave a directory before removing or moving it. The worker reports `EBUSY` for active names because it tracks open files by path. Directory mutations require root. The current path limit is 255 bytes including the mount prefix.

The worker exports and reopens the helper between requests after one
billion emulated instructions or 256 requests. This bounds each import's
lifetime on long browser sessions. No failed mutation is retried. Only
the helper is replaced, so guest file descriptors retain their offsets.

## Kernel test

After `make all`, set `PI` to the trusted unpacked archive and run

```sh
ZPL=1 node --experimental-wasm-jspi --test tests/zpl.test.mjs
```

This test creates a temporary sparse 4 GiB disk and boots a second kernel against it. It checks file contents, permissions, mount reporting, busy rejection and remount.

## Filesystem snapshots

Run these stock commands after creating the child dataset above.

```sh
zfs snapshot zones/test@before
zfs snapshot -r zones@tree
zfs list -r -t snapshot zones
zfs get createtxg zones@tree zones/test@tree
```

The guest submits all names in a request to illumos `dsl_dataset_snapshot` in one transaction. A name collision fails the entire recursive operation. The snapshots survive a cold restart. Snapshot creation properties, deletion and rollback are unsupported. Snapshots retain changed blocks, so watch the pool's available space while testing.

The browser test in `tests/zones.py` checks a conflicting recursive snapshot, a successful recursive snapshot sharing one transaction group and the list of persistent snapshots.

## Recover files into a writable clone

Create a new filesystem from an existing snapshot. Changes to the clone
leave the original filesystem and the snapshot intact.

```sh
zfs clone zones/test@before zones/recovered
cat /zones/recovered/note
zfs get origin zones/recovered
zfs get clones zones/test@before
```

The stock command invokes the guest's native DMU clone operation. The
source must be a snapshot of a supported filesystem. Choose a new direct
child of `zones` as the target. The same mountpoint checks as
`zfs create` protect existing files and nonempty directories. The browser
test checks the original snapshot contents and verifies that different
writes to the source and clone both survive a cold restart.

## Read a snapshot without creating a clone

Each mounted filesystem has a hidden, read-only `.zfs/snapshot` directory.
List snapshot names, inspect earlier files and copy back a chosen file.

```sh
ls -1 /zones/test/.zfs/snapshot
cat /zones/test/.zfs/snapshot/before/note
cp /zones/test/.zfs/snapshot/before/note /zones/test/restored
```

Use the path of the dataset being inspected. A recursive snapshot of
`zones` also snapshots its children, but their data belongs to those
children. For example, `/zones/.zfs/snapshot/tree` shows the pool root,
and `/zones/test/.zfs/snapshot/tree` shows `zones/test`.

The control directory lists names through the DMU snapshot cursor.
Reading a file opens the corresponding snapshot object set directly.
These views need no additional writable dataset or mount table entry.
The browser test checks nested reads, rejected writes and a file restore
after restarting with the same disk.

## Receive a full filesystem stream

With a mounted browser pool, a trusted ZFS send stream and a fresh
destination, run the stock utility.

    zfs receive -u zones/target </tmp/stream
    gzip -dc /tmp/stream.gz | zfs receive -u zones/second
    zfs list -rt all -o name,mounted,mountpoint zones

The isolated writer uses the PI’s dmu_recv_begin, dmu_recv_stream and
dmu_recv_end. Its input vnode requests up to 64 KiB at a time from a
regular tmpfs file, pipe or local socket pair. The receive stays on the
same writer across requests. Between input chunks the same import can
serve read-only queries. This lets imgadm check available space with
zfs list while its receiver waits for pipe data. Reads do not advance
the stream or extend its execution budget. A second mutation or direct
disk access still cancels an interrupted receive before reusing the disk.

For a direct child the mountpoint is none. The snapshot keeps its name
and GUID. A supported legacy ZPL v2 filesystem can be cloned from the
snapshot to read its files. The only supported nested destination is
`zones/<uuid>-partial/image` under a real quota-bearing imgadm holder with
canmount=noauto. That child inherits its mountpoint and uses canmount=noauto.

Use a single little-endian, full, uncompressed filesystem substream.
Force, incremental and resumable receives and property overrides are
unsupported. Use disposable test disks. The producer and isolated writer
can earn another execution window after at least 4 MiB of successful
receive input since the last window. Empty reads and errors do not count.
Each command can receive at most 128 extensions. Up to four of those
can instead follow 64 MiB of new TCP data or sequential staged file reads,
so downloading or verifying an image can finish before the receive starts.

To exercise the full-size receiver independently of imgadm and network
downloads, run the following after make site. Point BASE_ZFS at the
trusted base-64-lts 24.4.1 gzip stream and PI at the unpacked browser
archive. Node decompresses the file and hands the stream to the isolated
writer. The test uses a fresh sparse disk and checks the saved snapshot
GUID in a new guest. It then clones the snapshot, checks the mount in a
fresh kernel, reads the SmartOS release file and verifies that creating
a file fails with a read-only filesystem error.

Received ZPL v5 children use the guest libzpool system attribute (SA)
table and mount read-only by default, including clones. For example, after receiving
the pinned stream as zones/base, run

    zfs clone zones/base@snap89562 zones/readback
    cat /zones/readback/root/etc/release

ZPL v5 image mounts follow relative symlinks in file and
directory paths. For example, `readlink /zones/readback/root/etc/hosts`
returns `inet/hosts` and `cat /zones/readback/root/etc/hosts` reads
that file. The clone's `root/bin` points at `./usr/bin` and remains
dangling until the zone's `/usr` is available. Absolute targets, paths
that leave the dataset or enter its snapshot tree through a link, and
more than 20 link expansions fail. The browser-created ZPL v2 datasets
remain writable.

To append to the hosts file on this disposable clone, run

    zfs unmount zones/readback
    zfs mount -o rw zones/readback
    echo '192.0.2.11 testclone' >>/zones/readback/root/etc/hosts
    cat /zones/readback/root/etc/hosts

Root can also overwrite a range of existing bytes. For example, after
the append above, update the last octet of the new IPv4 address in place.
Check the offset against your file before writing. The line above has
21 bytes including the newline, with the last octet 13 bytes from EOF.

    file=/zones/readback/root/etc/hosts
    bytes=$(wc -c < "$file")
    printf 99 | dd of="$file" bs=1 conv=notrunc seek=$((bytes - 13))
    cat "$file"

The change survives restart. The clone returns to a read-only mount at
restart. Only root may write, and only to a nonempty, single-link SA
regular file owned by root with mode 0644, a trivial ACL and ordinary
file flags. The write must fit in its existing data block and one 64 KiB
request. Only appends extend the file. A positional write that crosses
EOF fails before changing any bytes in that write. Programs like dd may
issue several writes. The helper updates bytes, modification and change
times, archive flags and (on append) size in one transaction per write,
then waits for sync. File creation,
replacement, truncation, deletion, ACL changes and zone boot remain
unsupported on these images. Source images and snapshots stay read-only.
The helper refuses a read-only dataset and cannot update a dataset with
complete userspace accounting because libzpool lacks the ZPL callback.

    BASE_ZFS=build/base-64-lts.zfs.gz PI=/path/to/boot_archive node --experimental-wasm-jspi --test tests/base-receive.test.mjs

Run ZFS_RECEIVE=1 PI=/path/to/boot_archive python3 tests/zones.py
after make site. Both base64-encoded gzip fixtures are guest libzpool
dmu_send streams from zones/source@before. The small one contains a file
named test with the text “success” and a newline. The larger one contains
a file generated with printf '%1212416s' success. Its 1,268,920-byte
stream exceeds the 1 MiB pipe. After browser restart the test compares
the checksum and byte count on a clone and checks the nested mountpoint.

### Finish a staged image

After receiving a supported filesystem, the stock tools can rename
its snapshot, mount the image and move it to the matching UUID.
The holder must be empty before cleanup. For a test stream named
`@before` and the UUID stored in `$id`, run the following.

    source=zones/$id-partial/image
    zfs rename $source@before $source@final
    zfs mount $source
    zfs rename $source zones/$id
    zfs destroy -r zones/$id-partial
    zfs clone zones/$id@final zones/instance

The image retains `canmount=noauto`. After a restart, mount it explicitly
or clone the snapshot. Direct child filesystems and snapshots also support
nonrecursive renames. A staged image may move only to its own UUID.
Standalone sessions can print libshare warnings during a successful
rename because the SMF repository is offline. The browser receive test
checks the original GUID and clone data after another cold restart.

### Guest allocation checks

The release image’s libzpool duplicates empty receive-resume tokens with
libc `strdup`, then releases them through libfakekernel `strfree`. That
release expects a kmem allocation. The zvolctl helper redirects empty
strings requested by libzpool to its own `spa_strdup`. All other callers
use libc. This preserves the native resume-token logic and keeps cache
ownership consistent when libumem reclaims magazines.

Run the opt-in ZPL test with `PI` pointing to the unpacked browser image.

```sh
ZPL=1 node --experimental-wasm-jspi --test tests/zpl.test.mjs
```

The test requests dataset properties on a disposable pool with guest
`UMEM_OPTIONS=nomagazines`, making wrong-cache frees fail immediately.
The regular browser sessions use the stock allocator settings.
