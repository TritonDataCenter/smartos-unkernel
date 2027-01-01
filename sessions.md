# SmartOS console sessions

A standalone shell exposes a read-only `/var/adm/utmpx` with the 372-byte
illumos `futmpx` file layout shared by i386 and amd64. Its boot record
uses the guest wall clock minus the worker's monotonic elapsed time.
Each interactive root shell adds a record with the shell's PID, terminal,
session ID and start time. Closing a terminal removes its record. Noninteractive commands see no
logged-in user. Console access time follows submitted lines, which lets
`w` calculate idle time. Restarting the worker discards the records.
The standalone session has no historical `wtmpx` or host login data.

With **Run init**, the root remount switches accounting to session RAM.
The stock restarter can initialize `/var/adm/utmpx` and record boot time.
There is no historical `wtmpx`. The guest sees writable filesystem flags on `/var` and
`/var/adm`, but only designated paths accept writes. Other archive
files stay read-only. Records disappear on reboot. A child cannot send
SIGHUP to PID 1, so the restarter cannot request an init pipe that way.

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

## Console login

On the reference image, **Run init** with networking off reaches the
stock `/usr/lib/saf/ttymon` prompt. The browser displays the guest's
banner as plain text and pauses at `pollsys`. Select **Inspect boot in
Korn shell** to examine the guest. This opens a separate local developer
shell. The preview does not collect login credentials, authenticate a
user or wait for the multi-user milestone.

`/dev/wscons` shares the boot console. The unprivileged `/dev/sad/user`
device validates only `ldterm` and `ttcompat` through `SAD_VML`. Each
terminal tracks up to 16 module names for push, pop, look and find.
The existing browser line editor and termio adapter handle I/O.
Input flush discards queued input. Output already written to the
transcript stays there. General STREAMS processing, administrative
autopush and physical serial breaks are unavailable.

## Regular file archives

The guest's `tar` and `pax` can archive and extract regular files in
`/tmp`. These commands round-trip a binary and a text file. Use fresh
names in an empty session.

```sh
cd /tmp
print hello > note
cp /usr/bin/cmp tool
tar cf backup.tar note tool && tar tf backup.tar
pax -rf backup.tar
cmp tool /usr/bin/cmp && cat note
```

To keep the archive across restarts, [save the tar file to a disposable
ZFS volume](ZFS.md#saving-guest-files). Restore it into `/tmp` before
running `tar xf backup.tar`. Only extract archives you trust.

The worker resolves `openat`, `fstatat`, `faccessat`, `unlinkat`,
`fchmodat`, `fchownat` and `utimensat` against the supplied directory.
The boot filesystems stay read-only. Volatile files support one level
of subdirectories, ordinary permission bits and timestamps with signed
32-bit seconds. This example covers flat archives of regular files.
Special files, hard links and general recursive extraction remain outside
that support.

After building, run the guest tests with

```sh
PI=/path/to/boot_archive node --experimental-wasm-jspi --test --test-name-pattern='directory-relative|stock tar|faccessat|futimens' tests/live.test.mjs
```

## Shell pipelines

The shell worker runs one process at a time. A child that fills a pipe can
yield to its parent so the shell can start the next stage. Empty reads,
full writes and blocking waits give other stages a turn. Each direction
can buffer up to 1 MiB at a time. Queues allocate 16 KiB chunks
from the guest heap on demand and release them when the receiving end closes.
A read advances a ring cursor without shifting the remaining data. Local
socket pairs share the same queues.

Each pipe has its own inode so a program between two other commands can
distinguish standard input from standard output. Try these commands in the
guest. The second count should be twice the first.

```sh
/usr/bin/wc -c < /lib/libc.so.1
/usr/bin/cat /lib/libc.so.1 /lib/libc.so.1 | /usr/bin/cat | /usr/bin/wc -c
```

Writes up to the illumos `PIPE_BUF` of 5120 bytes are atomic. Larger writes
can be short. The worker retries only calls that transferred no bytes.
Nonblocking descriptors return immediately. A writer sees a broken pipe
when the last reader closes. Ctrl+C stops the foreground pipeline and
returns to the shell.

Blocking pipe reads, writes and `waitid` cooperate with the scheduler.
A deadlocked pipeline with no runnable peer can still get `EAGAIN`.

## Background jobs

The shell's direct children share the worker in turns of up to one million
guest instructions. A child can lower its priority with `nice`. Its turns
then get shorter. A sleeping process yields until its monotonic deadline.
A browser prompt keeps one pending input request while background jobs
run and can display their output before the next line is submitted.

Try these commands in the interactive Korn shell.

```sh
(sleep 2; print finished) & print parent
jobs
wait
/usr/bin/sleep 60 & job=$!
kill -STOP %1
jobs -l
ps -eo pid,pgid,s,comm
bg %1
kill -9 "$job"
wait "$job"; print status=$?
```

The last command prints 265, the Korn shell's 256 plus signal 9.
A parent can send `SIGKILL` to a suspended direct child. For `SIGTERM`,
`SIGHUP` and `SIGINT`, this path handles ignored signals and unblocked
default fatal actions. A single-threaded amd64 job can also handle these
signals, SIGUSR1, SIGUSR2 and terminal stop signals through its own libc
handler. For example, these commands run a trap in the child and report
its exit status.

```sh
(trap "print caught; exit 42" USR1; sleep 30) & child=$!
kill -USR1 "$child"; wait "$child"; print status=$?
```

Delivery uses the normal guest stack and preserves integer, SIMD and TLS
state. Alternate signal stacks, nested handlers, blocked signal queues and
syscall restart are outside this path. An interrupted wait gets EINTR.

A stopped process retains its descriptors, address space and timer deadline.
The shell can stop a background job by PID or job number. A group stop
also reaches pipeline producers in that terminal. `ps` shows state T.
Use `bg %1` to resume the first job in the background or `fg %1`
to wait for it in the foreground. Terminal stop signals such as SIGTSTP
work for an unblocked default action. SIGSTOP is unconditional.
SIGCONT resumes the job without invoking a guest handler.

Job names may appear as `<command unknown>`. Signals to unrelated processes
or other terminals remain unsupported. No host priority changes. Nested processes yield on pipes, waits and
sleep. They run between these points without a CPU time slice so that
programs using event ports retain their existing LWP scheduling.
Network waits can still block other processes.

Run the guest pipeline and job checks after `make all`.

```sh
PI=/path/to/boot_archive node --experimental-wasm-jspi --test tests/pipes.test.mjs tests/jobs.test.mjs
```

## Concurrent terminals

One worker supports the initial console plus three additional browser
terminals at `/dev/pts/1` through `/dev/pts/3`. Each extra terminal starts
a new session and has a separate command interpreter, foreground process
group, termios settings, window size, input queue and transcript. New
shells inherit the console's working directory when they start. Later
directory and shell variable changes stay local to that shell.

The worker parks each shell's process chain while waiting for input,
sleeping, polling with a timeout or yielding a long command to the browser.
The same kernel and filesystem remain available to other shells. All
sessions run as root and share the process table, disk, RAM files and
worker resource limits. Closing an extra shell releases its descriptors,
process slots and mappings. Ending the initial console ends the worker.

The browser owns the terminal master and submits canonical lines.
Guest programs can open their own slave or `/dev/tty` and read the
window size. Arbitrary `/dev/ptmx` allocation, character-at-a-time input,
and `SIGWINCH` delivery remain unsupported.
While a foreground command such as `/usr/bin/sleep 30` runs, Ctrl+Z sends
SIGTSTP to its foreground process group. This shortcut requires terminal
signals enabled and the default suspend character. Try it during
`prstat -Z`, then use `jobs -l` and `fg %1`. The monitor runs its
SIGTSTP handler to restore the terminal before stopping itself.

Open a second terminal while running `prstat -Z` and run `ps -ef`,
`who`, `tty` and `stty -a`. Ctrl+C affects the selected shell.

```sh
PI=/path/to/boot_archive node --experimental-wasm-jspi --test tests/terminals.test.mjs
```
