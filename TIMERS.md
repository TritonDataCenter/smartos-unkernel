# Guest clocks and timers

The amd64 shell's `time` builtin and the PI's `/usr/bin/time` use illumos
`times` and `times32`. Elapsed ticks come from the worker's monotonic clock
at 100 Hz. User ticks measure time spent executing kwemu across the
process's LWPs, including interpreter or JIT overhead. Waiting for a child
adds its user ticks and those of descendants it reaped. The worker does
not measure system CPU time separately, so system ticks stay at zero.

## Cooperative i386 timers

Each guest process can create one relative, one-shot CLOCK_REALTIME timer
with the default SIGALRM notification. The worker uses monotonic time for
the interval. An untimed poll or select with no ready descriptors waits
for the deadline and enters the initial LWP's installed signal handler.
The ordinary i386 signal frame restores the interrupted call with EINTR.
The timer is private to the process and cleared on exec. Cancelling
ITIMER_REAL with alarm(0) leaves the independent POSIX timer alone.

A separate i386 ITIMER_REAL one-shot can wake a detached child session
leader blocked in pause(2). The child needs a single initial LWP and a
SIGALRM handler. The worker parks its address space, returns to the
launcher, then checks the monotonic deadline when the root process next
runs or waits for input. On wake it enters the handler with EINTR in
the saved context. Blocking SIGALRM prevents parking. The timer is not
inherited on fork and this worker clears it on exec. A busy foreground
process can delay delivery.

The test runs the stock sendmail client queue runner on an offline guest.
It advances a controlled clock past the 15-minute deadline and checks
the launcher returned. Before parking, pause delivers an unmasked SIGCLD
to the installed handler so the runner can reap its child. The test checks
that no defunct child remains and that the runner sleeps again after SIGALRM.
The guest's wall calendar is unchanged. Mail delivery remains untested.

Both i386 and amd64 nanosleep yield immediately to another runnable LWP.
The worker reads a pair of 32-bit or 64-bit fields respectively. This lets
the periodic name service warning thread in `netstat` sleep while the
main thread queries the guest network stack. At the next
cooperative scheduling point after the deadline, the sleeping LWP is
eligible to run. Without a runnable peer, the worker idles as before.

Periodic and absolute timers, explicit sigevent structures, nonzero
alarm requests and asynchronous interruption of running code are outside
this implementation. Only the blocking calls described above support delivery.

With PI set to the unpacked SmartOS archive, run
`node --experimental-wasm-jspi --test tests/timers.test.mjs` after building.
