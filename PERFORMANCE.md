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

## Native worker JIT

After removing repeated decompression, CPU emulation accounted for over
97% of the time in `imgadm --version`. The native worker uses the pinned
kwemu JIT object and its matching JavaScript host. Each process owns its
own function table. A fork copies the emulated memory and registers and
resets the child's translation cache. Exec starts a fresh instance.
kwemu handles code invalidation and interprets blocks it cannot compile.
The wasm32 compatibility worker keeps the interpreter.

Building the native CPU with the JIT increases its uncompressed size from
about 792 KiB to 1.9 MiB. The worker loads it in parallel with the kernel.
The extra work is most useful for sustained computation. In two local
runs per mode with the decoded segment cache and the same platform image,
`imgadm --version` took 12.80 and 12.95 seconds with the interpreter,
7.12 and 7.02 seconds with the JIT. Both printed `imgadm 3.9.5`.
Small commands such as `uname -s` still took about 25 ms.

Build with `make site` and set `PI` to the unpacked boot archive. Run
these in separate Node processes for a comparison from cold startup.
The benchmark checks command output and measures the time to a new
prompt. It excludes browser network transfer and rendering. Use
`--cpu-prof` for a profile in a separate run since sampling adds overhead.

    JIT=0 node --experimental-wasm-jspi tests/performance.mjs
    JIT=1 node --experimental-wasm-jspi tests/performance.mjs

## Timezone cache

The guest libc checks a sequence number in `/var/run/tzsync` before
formatting dates. When the file is missing, it flushes its timezone
cache on every check. With the December archive a warm long listing of
`/usr/bin` retired about 46 million x86 instructions and made over 26,000
trips into the dispatcher. The standalone session now exposes the
initial zero page that illumos tzreload would create. The timezone files
are immutable, so the counter stays at zero. Reads and read-only mappings
work. Writable mappings and timezone reloads remain unsupported.

The same listing now retires roughly 8.3 million instructions with
fewer than 4,000 dispatcher trips. The test checks successful counter
opens across the listing, independently of machine speed.
