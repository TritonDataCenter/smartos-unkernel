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

The kernel exposes one flat directory. File creation applies the guest umask. Each mutation waits for its transaction group to sync. A resident read-write libzpool session handles subsequent queries and writes. The worker exports it before direct disk access. The isolated writer can grow its process heap to 128 MiB. Other processes retain the 32 MiB limit. Subdirectories, unlink, rename, attributes after creation, executable mappings and arbitrary pool layouts are outside this implementation.

Leave the directory and close its files before running `zfs unmount zones`. The guest rejects unmounts with active references. Use `zfs mount zones` for a normal remount or `zfs mount -o ro zones` for read-only access. Check `/etc/mnttab` for the active mode. The read-only mount option lasts for the current mount. The guest enforces file mode bits when a process drops root credentials. The read-only import checks that the ZPL v2 root carries the browser property `org.triton:browser=1` before enabling automatic read-write access.

After `make all`, set `PI` to the trusted unpacked archive and run

```sh
ZPL=1 node --experimental-wasm-jspi --test tests/zpl.test.mjs
```

This test creates a temporary sparse 4 GiB disk and boots a second kernel against it. It checks file contents, permissions, mount reporting, busy rejection and remount.
