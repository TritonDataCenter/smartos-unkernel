# Boot worker process information

The read-only `/proc` directory enumerates the worker’s initial process,
fork children, parked servers and unreaped zombies. The kernel resolves
`self` at open time. Each open file identifies a PID, so reusing a child
slot after wait cannot expose the new process through an old descriptor.

The reader's data model selects the illumos ILP32 or LP64 structure
layout. The subject's data model is retained inside psinfo and status.

* `psinfo` supplies IDs, credentials, command and arguments, start time,
  representative LWP state and time, and committed user pages in KiB.
  Every mapped kwemu user page is resident. SIZE and RSS both exclude
  page tables and untouched address reservations.
* `auxv` is the original exec stack vector saved in the process record.
  This supports libc getexecname and ISA dispatch for prstat.
* `status` and `sigact` provide process identity, heap and user time, and
  handler dispositions for w. They are partial records. Register sets,
  signal masks and flags, and child and kernel times are unavailable.

The console is the worker's sole terminal. CPU time covers the representative
LWP's measured execution in kwemu. Recent CPU and memory percentages are
unavailable and appear as zero. The stock prstat program skips PIDs 2
and 3, which a full illumos kernel reserves for system processes. It may
therefore omit early commands. Use `prstat -c -Z 1 1` for one sample on
the line console.

After `make all`, set `PI` to an unpacked SmartOS boot_archive and run
`node --experimental-wasm-jspi --test tests/procfs.test.mjs`.
The integration test mounts the image's /usr and runs its own ps and prstat.
