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
about 792 KiB to 1.8 MiB after lowering. The worker loads it in parallel with the kernel.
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

### CPU memory indices

The CPU needs about 299 MiB of linear memory per process. Binaryen lowers
its memory and function table indices to 32 bits so the engine can use
cheaper bounds checks. The JIT host requests the same memory type for
generated modules. The kernel still has its independent memory64 heap.
The guest page table and x86 registers retain their full widths. The
separate two-CPU build keeps its shared memory64 configuration.

With the same `tzsync` implementation, two runs per configuration in
memory64, lowered, lowered, memory64 order gave the following timings
in milliseconds. Each run used a new shell. Both directory listings
retired exactly the same instruction counts in either configuration.

| Command | CPU memory64 | CPU lowered |
| --- | ---: | ---: |
| `ls -la /usr/bin >/dev/null` | 206, 205 | 185, 186 |
| Repeat listing | 175, 181 | 159, 160 |
| `imgadm --version` | 7263, 7185 | 5920, 5813 |

The guest's Node runtime still executes about 940 million x86 instructions
to run `imgadm --version`. Samples span thousands of guest functions and
regions, including the V8 scanner, parser and property lookup code.

## Directory metadata

The standalone UFS reader scans directory entries from the first one
on each lookup. Long listings request metadata for the same names via
lstat, stat, pathconf and ACL calls. The boot instance now retains 1,024
metadata records for canonical paths under the mounted read-only /usr,
with a 127-byte path limit. Each hit checks the full pathname. A stat
that follows links never uses a cached symlink as the target. Dynamic
files, mount crossings, missing names and longer paths use normal lookup.

## Repeat visits with a saved image

On macOS arm64, using Playwright 1.58, a persistent disposable profile,
the January Rust image and the 128 MiB default, these are milliseconds
from local page navigation to the first visible, enabled shell input.
Each visit starts a new guest. No second image download is included.

| Browser | Page-only hashing, three boots | Page plus two workers, three boots |
| --- | --- | --- |
| Chromium 145 | 2687, 2712, 2698 | 1584, 1603, 1612 |
| WebKit 26 | 764, 603, 642 | 598, 453, 459 |

Both builds verified the same 4 MiB blocks against the same digest.
On Chromium, four concurrent page-thread digest requests took about
98 ms in one sample. Four separate workers took about 26 ms once started.
The browser build limits verification to three blocks in flight to bound
temporary memory. These workers only check image bytes and do not add
guest CPUs. Timings vary with browser load, storage and device.

After `make site`, run `python3 tests/demo.py` and then
`BROWSER=webkit python3 tests/demo.py` for the public download and repeat
boot check. Each prints one automatic startup time. Use
`NO_STORAGE=1 BROWSER=webkit python3 tests/demo.py` to check fallback.

## Quick start

The January 1 r2 image needs 124 distinct 64 KiB archive blocks to reach
the first prompt. Running `uname -s` and `ls -la` raises that total to 186.
The initial GET transfers those blocks in 5,847,814 gzip bytes, down 97.5%
from the 233,197,547-byte full download. Both numbers exclude site assets.
In one run per engine with a local web server and public Manta, click to
focused prompt took 2,941 ms in Chromium 145 and 2,956 ms in WebKit 26.
These are cold measurements with a fresh profile, not repeat-boot timings.

The pack contains that prefix followed by the exact public UFS. WebCrypto
verifies the compressed prefix before expansion. On a cache miss the worker
requests a 1 MiB range and verifies it with the pinned @noble/hashes SHA-256
implementation before serving a byte. Synchronous requests run only in
the guest worker. It retains up to eight recent ranges in addition to the
startup blocks and the normal 32 MiB archive cache. The build uses the same .mjs suffix for all browser modules so static
hosts can serve them with one JavaScript media type. Large sequential reads
can transfer more than a full download. Reload to choose the full image
if your connection fails or your browser blocks range requests.

Reproduce the profile with the unpacked public January r2 archive as PI.
Compression output can vary with zlib. Keep the generated manifest and
pack together. The packer checks the source digest and only writes locally.

    make site
    TRACE_BLOCKS=1 node --experimental-wasm-jspi tests/performance.mjs >build/working-set
    python3 tools/pack.py "$PI" build/working-set build
    cmp build/ranges.mjs boot/ranges.mjs
    SMARTOS_PACK=build/smartos-r2-9f018bb948fc-3afa20b6da29.pack node --test tests/quick.test.mjs
    python3 tests/quick.py
    BROWSER=webkit python3 tests/quick.py
