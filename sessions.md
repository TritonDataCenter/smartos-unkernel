# SmartOS console sessions

Each worker exposes a read-only `/var/adm/utmpx` with the 372-byte
illumos `futmpx` file layout shared by i386 and amd64. Its boot record
uses the guest wall clock minus the worker's monotonic elapsed time.
Starting the interactive root shell adds one console record with the
shell's PID, session ID and start time. Noninteractive commands see no
logged-in user. Console access time follows submitted lines, which lets
`w` calculate idle time. Restarting the worker discards the records.
There is no historical `wtmpx` or host login data.

`getloadavg` reports 1, 5 and 15 minute exponential averages in the
fixed-point units expected by illumos libc. The single worker measures
time executing guest instructions in kwemu and applies the decay factors
from illumos `calcloadavg` once per elapsed second, including idle time
while waiting at the prompt. These are approximations of guest load.
They exclude kernel time and run-queue waits and do not measure the host.

The image's `w` and `uptime` call `setppriv` before reading the session
database. The worker implements `PRIV_ON`, `PRIV_OFF` and `PRIV_SET` on
the calling process's effective and permitted sets. A process can enable
effective privileges only within its current permitted set. Reducing the
permitted set removes the corresponding effective bits immediately. A
child changes its own credential and leaves its parent's sets intact.

This support covers the credential changes made by those utilities.
It does not implement privilege checks across all worker syscalls,
inheritable or limit set changes, or isolated multi-user login.

After building, run the PI tests with

```sh
PI=/path/to/boot_archive node --experimental-wasm-jspi --test tests/sessions.test.mjs
```

## Shell pipelines

The worker runs each child before resuming its parent. Each pipe direction
can buffer up to 1 MiB while the reader waits. Queues allocate 16 KiB chunks
from the guest heap on demand and release them when the receiving end closes.
A read advances a ring cursor without shifting the remaining data. Local
socket pairs share the same queues.

Each pipe has its own inode so a program between two other commands can
distinguish standard input from standard output. Try these commands in the
guest. The second count should be twice the first.

```sh
/usr/bin/wc -c < /usr/bin/sysinfo
/usr/bin/cat /usr/bin/sysinfo /usr/bin/sysinfo | /usr/bin/cat | /usr/bin/wc -c
```

Writes up to the illumos `PIPE_BUF` of 5120 bytes are atomic. Larger writes
can be short. A full queue returns `EAGAIN` because the worker cannot yet
schedule the reader alongside the producer. Larger pipelines still risk
truncation if the writer ignores that error.

Run the guest pipeline and queue boundary checks after `make all`.

```sh
PI=/path/to/boot_archive node --experimental-wasm-jspi --test tests/pipes.test.mjs
```
