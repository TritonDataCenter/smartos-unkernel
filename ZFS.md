# ZFS in the SmartOS worker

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
