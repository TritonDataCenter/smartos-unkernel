# Two x86 workers

This is an opt-in experiment for the standalone shell. Follow the normal
build instructions first, then run `make serve-smp` and visit
[the local console](http://127.0.0.1:8048/?cpus=2). Choose a local boot
archive. The startup log shows the worker count. Leave off the query for
the regular build with JIT. The shared-memory build uses the interpreter
and can be slower for single-threaded work.

The extra target builds kwemu with x86 atomics into a separate prefix.
It needs shared WebAssembly memory64, JSPI, nested workers and a
cross-origin isolated page. The local server sets COOP same-origin and
COEP require-corp. A different host must set these headers too. The
worker falls back to the regular build if the optional module is missing
or the page lacks isolation. A failed running CPU stops the session
because a partially executed quantum cannot be replayed safely.

CPU 0 owns the illumos kernel, scheduling, disk and system calls. The
kernel continues to report one online CPU. When a second LWP is ready,
the helper can run it concurrently on the same process pages, with a
separate kwemu CPU, stack and register set. Both workers stop at a trap
or the instruction budget before the kernel can change any mapping.
The helper flushes its TLB on entry. Its trap waits for the corresponding
LWP to resume on CPU 0. This does not split one sequential command over
two CPUs. Kernel scheduling, CPU accounting and device I/O remain serial.

## Verification

With PI set to an unpacked image, run these from the repository root.

    make test-smp
    CPUS=2 python3 tests/storage.py
    CPUS=2 ISOLATE=0 python3 tests/storage.py

The first test requires two x86 register sets to meet at a barrier in
one quantum, then verifies 200,000 locked increments of a shared word.
The PI test checks that the stock zpool scanner retires instructions on
the second worker and reads the label areas. The browser tests exercise
the isolated build and the fallback with disposable disks.
