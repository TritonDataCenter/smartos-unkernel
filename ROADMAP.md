# SmartOS on Unkernel roadmap

The first end-to-end goal is a native SmartOS zone that survives a browser
restart. A visitor should be able to import a base image, create a zone,
log in and find their data again after reopening the page.

## Where we are

The [preview](https://tritoncloud.io/try-smartos/) runs an amd64 Korn shell
and SmartOS tools in a browser worker. The boot image is read-only. A
separate browser disk can retain files in /zones or ZFS volume data. The shell bypasses service
startup and the guest currently has only the global zone. See the
[build and test guide](README.md) for the two boot paths.

## P0 · Make the shell and disk useful together

These four tracks can progress in parallel. Check off a milestone only
after its guest or browser test passes. Record measured timings and the
test environment in [performance notes](PERFORMANCE.md).

### Startup and desktop

- [x] Reuse a verified public image after reload without another image
  request. Test both pinned releases, cancellation, invalid data, denied
  storage and upgrades. Keep local images private and disk attachment explicit.
- [x] Offer automatic startup from a verified local copy, with a way back
  to the chooser after an interrupted boot. Measure navigation to a usable
  prompt on Chromium and WebKit. Target under two seconds on repeat visits.
- [ ] Reduce the full download size without introducing network waits during
  shell commands. Keep startup on a complete, verified image.

### Persistent storage

- [x] Write and reopen a [ZFS volume](ZFS.md) on a separate browser disk.
- [x] Verify snapshot reads after overwriting the live data and reopening the disk.
- [x] Create independent [writable clones](ZFS.md#writable-volume-clones) of volume snapshots and verify after restart.
- [x] Copy binary files up to 1 MiB into a volume and compare restored
  bytes after a cold restart. The caller tracks the offset and length.
- [x] Create and extract regular file archives in guest temporary storage
  using stock [tar and pax](sessions.md#regular-file-archives).
- [x] Inspect a [read-only pool import](ZFS.md#inspect-the-imported-pool) with stock
  `zpool status`, `zpool list` and `zpool get readonly zones`.
- [x] Read [named ZFS volumes and snapshots](ZFS.md#query-a-named-volume)
  through the guest's `zfs list` and `zfs get` commands.
- [x] Run stock `zpool create zones c0t0d0`, `zpool status` and `zfs list`.
  Mount [the root filesystem](ZPL.md) and verify regular files after a cold restart.
- [x] Create a [child filesystem](ZPL.md#child-filesystems) with `zfs create zones/test`. Verify independent data after restart.
- [x] Create recursive filesystem snapshots with the stock `zfs snapshot`
  utility. Check transaction groups and list snapshots after restart.
- [x] Verify independent writes to filesystem clones after a cold restart.
- [x] Receive a [full filesystem stream](ZPL.md#receive-a-full-filesystem-stream) using the stock utility.
  Check the snapshot GUID, clone contents and failure handling on a disposable pool.
- [x] Replay the complete base-64-lts 24.4.1 stream through guest libzpool
  and verify its snapshot GUID after restart. The test decompresses the stream in Node.
- [x] Read a ZPL v5 clone of the base image after restart. Verify its release file,
  follow relative links within the dataset and refuse writes to the read-only mount.
- [x] Opt a ZPL v5 clone into [single-block appends](ZPL.md#receive-a-full-filesystem-stream)
  and verify the saved hosts file and unchanged snapshot after restart.
- [x] Edit an existing byte range in the same clone with dd conv=notrunc.
  Check EOF rejection, cold restart, the snapshot and a second clone.
- [ ] Import the pool directly in the kernel.
- [x] Expose quota, export, import and recovery controls. Test out-of-space
  errors, two tabs competing for one disk and interrupted writes.
  Never initialize a disk that contains unrecognized data.

### Processes and services

- [x] Reproduce and fix silent truncation of multi-page pipelines within the
  [1 MiB queue limit](sessions.md#shell-pipelines). Compare
  byte counts and content with the input and test limits explicitly.
- [x] Schedule foreground producers and consumers concurrently. Verify content
  beyond the buffer limit, early close, interruption and child cleanup.
- [x] Run [background jobs](sessions.md#background-jobs) while the prompt remains available. Test signals
  and child cleanup.
- [x] Give each of four shell tabs its own PTY in one guest. Verify `prstat`
  alongside `ps`, resize, targeted interrupt and tab cleanup.
- [x] Stop and resume process groups with Ctrl+Z, jobs, bg and fg.
- [x] Run [normal-stack signal handlers](sessions.md#background-jobs) in single-threaded amd64 child processes.
- [x] Start init and SMF with a [writable session repository](README.md#writable-smf-repository).
  Check `svcs -xv` and set, read and remove a service property.
- [x] Run the guest IP management daemon with reduced credentials and
  answer loopback queries through the service door.
- [x] Reach the SMF single-user milestone on the reference image.
- [x] Start the stock cron service and wake it twice through its FIFO.
- [x] Wake the detached i386 sendmail queue runner through a one-shot
  [alarm](TIMERS.md) and observe it pause again with a controlled clock.
- [x] Bind the global zone status channel with the stock sysevent tool.
  Verify channel names, binding counts and cleanup after the last close.
- [x] Bind the legacy zone and ZFS watchers to process-owned subscriber
  IDs. Verify both attach callback doors before requesting event classes.
- [x] Deliver test publications to a zone status callback through the stock
  subscriber door. Check two JSON responses and a subsequent shell command.
- [x] Deliver legacy EC_zone create and sync events from stock zonecfg.
  Verify the watcher output and the saved configuration after a restart.
- [x] Report successful dataset creates and clones to the ZFS history
  watcher. Verify all four vminfod watchers register during startup.
- [x] Deliver one-shot changes for the sysinfo cache in mounted /tmp
  and keep the file watcher alive in the init inspection shell.
- [ ] Produce native zone status changes and cover other ZFS history events
  used by vminfod. Its service status alone cannot prove readiness.
- [x] Verify a local vminfod endpoint in the offline init inspector.
  Require a pong, the vmadm inventory and another pong in one guest.
- [x] Keep the metadata agent subscribed to VM events during offline
  startup. Check the live listener count in the inspection shell.
- [x] Reach the stock [workstation login prompt](sessions.md#console-login)
  with Run init. Verify the guest banner and access to the inspection shell.
- [ ] Complete startup and restart a service.

### Networking

- [x] Provide [opt-in Wisp](NETWORK.md) for outbound IPv4 TCP.
- [x] Support [IPv4 loopback listeners](NETWORK.md#guest-only-ipv4-tcp) without a relay. Verify bind,
  connect, accept, bidirectional I/O, refusal and close.
- [x] Serve a [foreground HTTP response](NETWORK.md) over guest loopback and
  preview it in an isolated browser origin. One GET per shell submission.
- [x] [Refresh a background HTTP service](NETWORK.md#background-servers) over guest loopback.
- [ ] Offer a managed, opt-in relay with destination and resource limits.
  Verify real image service downloads, TLS failures and offline behavior.

## P1 · Prove the native-zone workflow

- [x] [Persist a joyent-brand configuration](README.md#persist-a-zone-configuration)
  with stock zonecfg in an alternate root. Verify its UUID and configured
  state across a browser restart. Runtime isolation remains pending.

- [x] Install a small compressed ZFS fixture using Rust `imgadm install`.
  Reopen the browser disk and verify a clone of `@final` against its source.
- [x] Import two compressed fixtures, including a 1.21 MB file, through a local Wisp test server with
  `imgadm import`. The test server has no external connections.

- [x] Import pinned base-64-lts 24.4.1 with Rust `imgadm import` and a
  paced local Wisp source in Node. Check the persisted manifest digest,
  snapshot GUID and cloned release file after a cold restart.
- [x] Install the pinned base image offline in Chromium using Storage and
  a 512 MiB kernel heap. Reopen the disk, check the digest and snapshot
  GUID and read the release file from a clone.
- [x] Import the pinned base image in Chromium through a paced, local
  WebSocket Wisp fixture. Reopen the disk in a separate browser process
  with networking disabled and verify a clone.
- [ ] Verify an end-to-end import from a remote image service through a managed relay.

1. Run `vmadm create` with a joyent-brand manifest. Check the zone through
   `vmadm list`, `zoneadm list -cv` and `zlogin`. Verify separate process,
   filesystem and network views before claiming isolation.
2. Stop, start and reboot the zone. Reopen the browser and verify files
   written inside it. Remove the test zone without affecting its base image.

See [native-zone prerequisites](README.md#native-zone-prerequisites) for
the current probes. A successful volume write alone cannot satisfy these steps.

## Triton Cloud demo

The demo should let a visitor operate a disposable Triton installation
from the desktop, inspect the same zone at the shell, then return to
AdminUI and see the result of that action.

- [x] Navigate a guest HTTP service by path and query in the
  [guest browser](NETWORK.md#guest-browser). Test links and history in
  Chromium and WebKit with external requests disabled.
- [x] Read JSON and chunked responses up to 1 MiB.
- [x] Load PNG images on request from the current guest port without fetching host URLs.
- [x] Load basic tag styles on demand from the guest port without fetching external resources.
- [x] Send [JSON POST requests](NETWORK.md#send-json-to-an-api) manually to
  a guest listener. Verify that browser navigation only sends GET.
- [x] Query the guest VM inventory and service status in Browser.
  Compare the inventory with vmadm in the same inspection shell.
- [ ] Support API requests issued by an isolated guest application.
- [ ] Run a scripted app on an origin isolated from the main site and
  its disk. Verify guest sessions cannot read the parent page or access
  other visitors' sessions.
- [ ] Bring up AdminUI with its required Triton services and disposable
  demo identities. Verify an action in AdminUI changes guest state and
  that the shell and UI agree after reopening the browser.

## Follow-on work

- Save and restore sessions, including terminal state. Detect incompatible
  images and handle disconnected sockets on restore.
- [x] Copy local files into a fresh shell for one session.
- [x] Download regular files up to 8 MiB from /var/tmp at the main shell prompt.
- [x] Display a one-time [system report](NETWORK.md#system-report) from the guest in Browser.
- [x] Show [live process activity](procfs.md#activity-monitor) across shells, with
  CPU time, memory and disk storage. Match a running process against guest ps.
- Add private networking through Tailscale and a documented embedding API.
- Benchmark [parallel workers](SMP.md) and memory pressure with real workloads.
  Track guest CPU count separately from emulator helpers.
- Explore DTrace after native zones work.
  Hardware guests, GPU acceleration and peripheral passthrough are deferred.
