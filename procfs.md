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

## Activity monitor

Choose the pulse button beside Settings at the shell prompt. The desktop
samples the same process slots as /proc, including other shell tabs and
unreaped children. The worker returns short command names, PID, parent PID,
zone ID, resident KiB and CPU milliseconds. It omits arguments and environment
variables. The heap figure is the configured kernel heap size. Disk storage
reflects the attached browser disk.

Sampling runs once a second while the monitor is visible, with at most one
request outstanding. Busy guests may update more slowly. A sample does not
launch a command or change the active terminal. **Back to console** restores
the current draft. Run `PI=/path/to/boot_archive python3 tests/terminals.py`
after `make site` to compare a live prstat process with ps on a second shell.
Set `BROWSER=webkit` to repeat on the compatibility runtime.

## CPU accounting

CPU time covers the representative
LWP's measured execution in kwemu. Recent CPU and memory percentages are
unavailable and appear as zero. The stock prstat program skips PIDs 2
and 3, which a full illumos kernel reserves for system processes. It may
therefore omit early commands. Use `prstat -c -Z 1 1` for one sample on
the line console.

After `make all`, set `PI` to an unpacked SmartOS boot_archive and run
`node --experimental-wasm-jspi --test tests/procfs.test.mjs`.
The integration test mounts the image's /usr and runs its own ps and prstat.
