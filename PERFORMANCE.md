# Measuring shell performance

The outer boot archive contains an indexed gzip volume at `/usr.lgz`. A
directory walk alternates between UFS metadata and file data. With only
one decoded segment this forced the same 128 KiB segments through zlib
again and again, even with every compressed byte in the worker's disk
cache. A Node CPU profile of boot and three `ls -l /` calls showed more
than ten times as many samples in inflate and Adler-32 as in kwemu's
x86 operation loop.

Each boot instance now keeps the 16 most recently used segments of that
read-only volume (2 MiB total, up from 128 KiB, separate from the kernel
heap). Failed decompression invalidates the slot before any partial data
can be returned. The cache ends with the boot instance.

## Local comparison

These are median milliseconds from three fresh sessions per build using
Node 24.14.1 with JSPI, the 128 MiB heap, the worker's compressed disk
cache and the 20261207T202507Z archive. The builds used the same kwemu
interpreter. Run the commands in order in a standalone shell, timing from
submission to the next prompt. The startup measurement includes local
module loading and mounting the image. Times vary with host load.

| Operation | One segment | 16 segments |
| --- | ---: | ---: |
| First prompt | 754 | 134 |
| `uname -s` | 25 | 25 |
| `ls -l /` | 338 | 63 |
| Repeat `ls -l /` | 333 | 54 |
| `ls -la /usr/bin >/dev/null` | 11675 | 743 |
| `/usr/node/bin/node -e "console.log(42)"` after `zfs list` | 7257 | 1729 |

To verify reuse independently of wall-clock time, build the modules and
run the PI test below. It counts backing reads during interleaved access,
then checks the bytes reloaded after eviction.

    PI=/path/to/boot_archive node --experimental-wasm-jspi --test tests/lofi.test.mjs
