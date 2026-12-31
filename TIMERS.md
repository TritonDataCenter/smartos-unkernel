# Cooperative i386 timers

Each guest process can create one relative, one-shot CLOCK_REALTIME timer
with the default SIGALRM notification. The worker uses monotonic time for
the interval. An untimed poll or select with no ready descriptors waits
for the deadline and enters the initial LWP's installed signal handler.
The ordinary i386 signal frame restores the interrupted call with EINTR.
The timer is private to the process and cleared on exec. Cancelling
ITIMER_REAL with alarm(0) leaves the independent POSIX timer alone.

A nanosleep with another runnable LWP yields immediately. At the next
cooperative scheduling point after the deadline, the sleeping LWP is
eligible to run. Without a runnable peer, the worker idles as before.

Periodic and absolute timers, explicit sigevent structures, nonzero
alarm requests and asynchronous interruption of running code are outside
this implementation. The timer does not interrupt other blocking calls.

With PI set to the unpacked SmartOS archive, run
`node --experimental-wasm-jspi --test tests/timers.test.mjs` after building.
