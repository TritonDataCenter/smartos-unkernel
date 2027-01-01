# Guest networking

## Optional outbound TCP

The default is offline. In **Settings → Network**, check **Use a Wisp relay**,
enter a trusted Wisp v1 endpoint such as `wss://relay.example.org/wisp/`
and click **Reboot**. Use your own URL. Allow the page origin on your relay.
The relay can see destinations and plaintext traffic. Only enable it for
images you trust. The browser retains the endpoint for this page only.
Plain ws:// is limited to a loopback relay on a local HTTP development page.

```sh
ifconfig -a
getent hosts tritoncloud.io
curl -sS -o /dev/null -w '%{http_code}\n' https://tritoncloud.io/
```

The worker opens one WebSocket per image session. A failed handshake
leaves the shell offline. Restart to reconnect after a disconnect. The
guest sees a read-only wisp0 IPv4 interface. The local resolver answers A
queries with stable addresses starting at 198.18.0.1 for up to 256 names.
The relay resolves the actual name when TCP connects. Even an unknown name
can get a local address. AAAA queries return no data. The standalone shell
sets CURL_CA_BUNDLE to the guest's /usr/share/ca-certificates/cacert.pem.
TLS runs in the guest. The browser supplies no host CA files.

Wisp carries outbound TCP only. It does not expose guest listeners,
external UDP, external ICMP, or Tailscale. The relay controls which hosts
and ports are reachable. Wisp v1 has no connect acknowledgement or TCP
half-close. Refusals arrive as socket errors after connect. The client
limits each worker to 16 streams, 16 MiB of receive buffers in total and
up to 8 MiB on a single stream. Buffers grow from 256 KiB as bursts
arrive. Growth is limited to a share of the budget based on the number
of open streams. Empty buffers above 1 MiB are released. A relay can
still outrun a guest, which closes that stream with ENOBUFS. Allow
15 seconds per blocking wait. A guest read can consume several 16 KiB
chunks of queued data. This lets edge-triggered clients drain a burst
before waiting for another read notification. Peeking leaves the stream
unchanged. A relay must enforce its own destination,
address, origin and resource policies.

Run the local tests with PI set to an unpacked boot_archive. These use a
test transport and require no relay.

```sh
make site
node --experimental-wasm-jspi --test tests/{network,dns,wisp}.test.mjs
```

## Guest-only IPv4 TCP

The worker can pair IPv4 TCP sockets on 127.0.0.1 with or without Wisp.
A listener can bind to 127.0.0.1 or 0.0.0.0, but only clients in that
worker can connect. Port zero chooses an ephemeral port. No host or
browser port is opened. A connection to a missing listener returns
ECONNREFUSED. An off-link connection without Wisp returns ENETUNREACH.

The adapter supports bind, listen, connect, accept, peer and local
addresses, poll readiness, full-duplex read/write and send/recv, peek
and shutdown. All 32 local endpoints share the worker lifetime. A listener
queues up to eight unaccepted connections. Each endpoint holds up to
16 KiB of unread data. A full backlog refuses new connections. The last
listener close drops pending connections and leaves accepted streams open.
There is no TCP TIME_WAIT state and live binds remain exclusive even with
SO_REUSEADDR.

The interactive shell can suspend a process on a blocking accept and run
other jobs. An empty nonblocking accept, empty read or full write returns
EAGAIN. An idle local-only poll with a timeout returns zero immediately.
The netcat test in tests/network.test.mjs runs the PI's own
`nc -4 -d -l 127.0.0.1 8080` and inserts a guest client at the accept
syscall boundary. It verifies a request survives client close before
accept.

## Guest HTTP preview

From a ready shell, open **Settings → Network → Prepare preview** and
press Enter in the console. At an empty prompt the page inserts this
editable command. The shell runs only when you submit it.

```sh
printf 'HTTP/1.0 200 OK\r\nContent-Type: text/html\r\n\r\n<h1>Hello from SmartOS</h1><p>%s</p>' "$(uname -a)" | nc -4 -l 127.0.0.1 8080
```

The guest's netcat receives a single HTTP/1.0 `GET /` through the IPv4
loopback queue and serves the result of the guest's own `uname` command.
**Browser** displays the response when the prompt returns. Select
**Console** to see the request and use the shell again. To serve your own
response, enter your command before preparing the preview, or edit the
example before pressing Enter. Match the listener port to the chosen port.
**Cancel preview** disarms the request and leaves the command editable.

Only the first new listener on that port during the next submission gets
a request. This works offline, never forwards traffic to Wisp and does
not expose a host socket. The worker closes the client at the next input
prompt. Restart clears the last response.

### System report

At an empty prompt, choose **Settings → Network → Prepare system report**.
Review the command and press Enter. The shell collects `uname -a`,
`zoneadm list -cv`, `df -k` and `ps -eo pid,ppid,comm` before starting
a single-use guest listener. Browser displays the plain text response.
The subshell keeps the report variable out of the session. The process
list omits arguments. Run the command again through Network for a
fresh report. Refresh alone needs a running listener.

### Background servers

Open **Settings → Network**, set the port and choose **Insert background
server** at an empty shell prompt. Press Enter to run the editable example.
It serves ten requests using the guest's Korn shell and netcat. The shell
increments a counter and launches a new listener for each response.
Reopen **Settings → Network** and choose **Preview now**. Use **Refresh**
in the Browser tab to send a fresh GET to the same port without submitting
a command. The console stays available for other work.

Preview now also works with an existing server on the chosen guest port.
A missing listener fails immediately. The worker permits one preview at a
time, waits five seconds for the server to close its response and cancels
an unaccepted request on timeout. The shell scheduler retries blocking
accepts every 100 ms. The prepared foreground command still fails promptly
if its listener uses a different port.

### Guest browser

To inspect the local VM service, turn off networking and choose Run init
on the Rust image. Open the inspection shell, then Browser. The VM service
buttons send GET requests to /status, /vms and /ping on guest port 9090.
No shell input is needed to wake the listener. Return to Console to run
`vmadm list` against the same inventory. An empty array means there are
no VMs to list. The standalone shell does not start the service.

Test after `make site` with
`VM_INVENTORY=1 PI=/path/to/rust.ufs python3 tests/preview.py`.

Select the globe next to Terminal in the desktop panel. Enter
`http://127.0.0.1:8080/` or `localhost:8080` after starting a server.
A path such as `/status?limit=3` keeps the current guest port. Back,
Forward and Refresh send new HTTP GET requests. The browser retains up
to 32 addresses for this session and clears them on restart.

Up to 16 links on the same loopback port appear as buttons above the
document. Moving between ports requires editing the address. Only the
worker's guest loopback socket receives these requests. The host browser
does not open a socket to its own localhost. Request paths including
the query can use up to 2048 encoded bytes. Fragments are unsupported.

#### Send JSON to an API

Start the [background server](#background-servers) and choose **Preview
now**. In Browser, replace the address with `/change?dry=1`, expand
**POST JSON**, enter `{"name":"demo"}` and select **Send POST**.
The example increments its counter. In Console, netcat prints the
HTTP request, including the body. Use a service that accepts JSON to
exercise a real API. Avoid secrets in the address and body.

**Send POST** is the only action that sends a body. It requires a running
guest listener and valid JSON up to 8192 UTF-8 bytes. The guest receives
one HTTP/1.0 POST with `Content-Type: application/json` and the exact byte
length. No cookies, custom headers or browser credentials are forwarded.
The response uses the same static sandbox as GET. The worker does not
retry after a timeout, which can occur after the server handles the POST.

Navigation clears the editor. History stores just the address. Go,
Enter in the address bar, links, Back, Forward and Refresh always use GET,
even when revisiting a POST address.

#### Images and styles

A guest page can offer up to four PNG images within the 16-button limit.
Select **Load image** to request one from the same guest port and place it
in the page. Images do not load automatically. You can also open a PNG
directly in the address bar. Each image needs an HTTP 200 response with
Content-Type `image/png` and dimensions up to 2048 by 2048 pixels.

Select **Load styles** to request the first same-port stylesheet (HTTP
200, `text/css`, up to 64 KiB). The guest browser rebuilds simple tag
rules for the supported elements and body. It accepts hex colors and
background colors, text alignment, generic fonts, weight and italics.
It drops URLs, imports and complex selectors. Opening CSS directly
shows its source. Scripts remain disabled.

The sandboxed frame has an opaque origin and displays PNG, UTF-8 plain text,
JSON as text or a subset of static HTML. The preview preserves basic headings, lists,
tables and text formatting. It strips attributes, scripts, forms, links
and external resources. Only the decoded HTTP body of an accepted PNG can supply an image data URL. The browser has one 1 MiB response buffer including
up to 16 KiB of headers. It accepts plain or chunked HTTP bodies, including
chunks that split a UTF-8 character. Compression, trailers and chunk
extensions are unsupported. Ordinary guest sockets keep their 16 KiB queues.

After `make site`, run `PI=/path/to/boot_archive python3 tests/preview.py`
with Playwright. Repeat with `BROWSER=webkit`.

## Guest loopback

The SmartOS platform's i386 `/usr/sbin/ping` runs through its own resolver
and socket calls. libc probes `/dev/udp` and `/dev/udp6` for configured
address families. The port exposes these read-only transport handles and
answers the interface ioctls from the same lo0 configuration as ifconfig.

The guest handles ICMP echo on 127.0.0.1 and ICMPv6 echo on ::1. The
handler validates the destination and request type, checks IPv4 ICMP
checksums and supplies the raw IPv6 checksum. The socket holds one reply,
including the request identifier, sequence number and payload. IPv4 raw
receives include the IP header. Timestamps have millisecond resolution.
Repeated probes use the cooperative timer and signal path in [TIMERS.md](TIMERS.md).

Try these commands in the browser shell.

```sh
ifconfig -a
ping localhost
ping 127.0.0.1
ping ::1
ping -ns 127.0.0.1 57 2
```

ICMP packets stay inside this guest, even with Wisp. Off-link IP literals
resolve but sending fails with `Network is unreachable`.
This is an echo-only implementation. It supports a single i386 XPG4.2
iovec, payloads fitting the 8192-byte lo0 MTU, and no fragmentation or
outbound ancillary data. UDP continues to use separate local port queues.

With PI set to an unpacked platform image, build and run
`node --experimental-wasm-jspi --test tests/network.test.mjs`.
