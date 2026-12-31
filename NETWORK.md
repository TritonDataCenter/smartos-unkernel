# Guest loopback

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

No packets leave the guest. Off-link IP literals resolve but sending fails
with `Network is unreachable`. There is no external DNS server or tunnel.
This is an echo-only implementation. It supports a single i386 XPG4.2
iovec, payloads fitting the 8192-byte lo0 MTU, and no fragmentation or
outbound ancillary data. UDP continues to use separate local port queues.

With PI set to an unpacked platform image, build and run
`node --experimental-wasm-jspi --test tests/network.test.mjs`.
