# UDP transport and protocol conformance review

Reviewed: **2026-12-30**, at `3ca369a` (FreeRDP 3.33.0 plus the Sheltie patch
stack). This is a list of findings, not of decisions: nothing here has been fixed
yet, and line numbers refer to that commit.

Evidence labels:

- **Reproduced**: run against a loopback server or a local build, and observed.
- **Read**: follows from the code, not triggered.

"MUST" and "SHOULD" quote the Microsoft Open Specifications. Windows 10 1809,
Server 2019 and later use the RDP-UDP2 data phase, called v3 below. The v1/v2
rules matter only for older servers. FreeRDP implements only the client side of
UDP.

Security-relevant findings are left out on purpose. They need private reporting, as
[SECURITY.md](../../SECURITY.md) asks.

## Fix first

| # | Finding | Evidence | Origin |
|---|---|---|---|
| 1 | The client goes silent after an 8 s network gap, then the server may drop the session | Reproduced | upstream |
| 2 | Lost uploads recover slowly: a reported loss never triggers a resend | Reproduced | upstream |
| 3 | Above 300 ms round trip every upload datagram is sent 2 to 3 times | Reproduced | upstream |
| 4 | UDP setup gives up after 2 retransmissions, the specification requires at least 3 | Reproduced | upstream |
| 5 | Sanitizer build options silently do nothing with Clang, CI presets included | Confirmed by CMake trace | upstream |
| 6 | UDP is on by default although the comment says it needs a switch | Confirmed with the parser | upstream |

### 1. The client goes silent after an 8 s gap

`libfreerdp/core/rdpudp.c:687-693`, `2025-2030`

After 8 s without a datagram the client stops acknowledging until the server's
next AckOfAcks. That pause is deliberate: Windows resets the connection on an ACK
for numbers it has not sent. The keepalive goes through the same function, so it
is dropped too, while `lastSent` is updated as if it had gone out.

After a 9 s one-way gap the client sent nothing for the next 16 s while still in
the established state. The server's own timeout is 16 s, and a lost tunnel ends
the whole session.

[MS-RDPEUDP2] 3.1.1.3: "If there is no data to send, each endpoint MUST
periodically acknowledge the last received datagram."

It depends on whether Windows sends an AckOfAcks soon after the gap, which was
not tested. If it does, the client recovers. This could be related to the open
disconnect investigation in the
[3.33.0 rebuild record](rebase-3.33.0-inventory.md), but nothing proves it. In a
capture, look for more than 8 s with nothing inbound, inbound traffic resuming, no
outbound UDP afterwards, and a disconnect about 16 s later.

Suggested fix: in that state send a keepalive without an ACK, for example only
OverheadSize or DelayAckInfo. Check against Windows that this refreshes its timer.

### 2. Slow recovery of lost uploads

`libfreerdp/core/rdpudp.c:392`, `1490-1533`, `1991-2023`

A loss reported by the server is only counted for the statistics. The resend waits
for the timer, which starts at 300 ms and doubles with every resend.

A hole reported three times on a path without delay was resent after 300 ms. With
the upload path dead for a while, a waiting chunk arrived this long after the path
was back:

| Upload outage | Extra delay |
|---|---|
| 3 s | 1.5 s |
| 5 s | 4.3 s |
| 10 s | 8.9 s |
| 14 s | 4.9 s |

Ordinary mouse and keyboard input stays on TCP. What waits is dynamic channel data
on the tunnel: graphics frame acknowledgements, touch, display changes and, where
tunnelled, the clipboard. Delayed frame acknowledgements could also hold up the
picture (read, not tested).

[MS-RDPEUDP2] 3.1.1.2.3 describes loss detection by reordering and by timeout.
Only the timeout exists here. [MS-RDPEUDP] 3.1.1.4.1 has the same rule for v1/v2:
a packet counts as lost once three later ones are acknowledged.

Suggested fix: resend once three later packets are acknowledged. When a silence
ends, resend the oldest datagram at once and reset the backoff.

### 3. High round trip time

`libfreerdp/core/rdpudp.c:347`, `1167-1181`

| Round trip | Transmissions per datagram |
|---|---|
| 200 and 290 ms | 1 |
| 400 ms | 2, for every datagram |
| 650 ms | 3, for every datagram |

The estimate starts at zero, and retransmitted datagrams are never measured, so
above 300 ms it never learns the real round trip. [MS-RDPEUDP] 3.1.6.1: the timer
MUST be the minimum timeout or twice the round trip, whichever is longer.

Suggested fix: seed the estimate from the SYN exchange. In v3 a resend gets a new
number, so its ACK is unambiguous and can be measured once `p->sent` is updated on
resend.

### 4. SYN attempts

`libfreerdp/core/rdpudp.c:133-138`

The comment says "Ten, a second apart" and explains that 4 attempts were too few
on a lossy line. The constant is 3, so the client sends 3 SYNs and fails after
3.0 s. [MS-RDPEUDP] 3.1.5.2 asks for three to five retransmissions, and Windows
does three at 800 ms. At the 43% loss named in the comment, about 8% of the setups
fail from lost SYNs alone.

Suggested fix: 4 to 6 attempts. Ten would exceed the specification, so the comment
needs correcting too.

### 5. Sanitizer options do nothing

`CMakeLists.txt:89`, `95`

`CompilerFlags` is included before `CompilerDetect`, so the compiler is not known
yet when the flags are chosen. With Clang, `WITH_SANITIZE_ADDRESS`,
`WITH_SANITIZE_MEMORY`, `WITH_SANITIZE_THREAD` and `WITH_NO_UNDEFINED` have no
effect. These presets in `ci/cmake-preloads` ask for ASan and do not get it when
they build with Clang: `config-macosx.txt:14`, `config-freebsd.txt:45`,
`config-qa.cmake:25`, `config-linux-all.txt:51`.

Suggested fix: include `CompilerDetect` first, and fail the configuration when the
option is on but the flag is missing.

### 6. UDP is on by default

`libfreerdp/core/settings.c:1102-1111`

The comment says a client uses UDP only with `/multitransport:udp`, but
`SupportMultitransportUdp` defaults to `TRUE`. The default flags also lack
Soft-Sync, which `/multitransport` adds. Decide which one is meant and align the
comment, the default and the flags.

## Protocol conformance

### Deviations

| Rule | Specification | FreeRDP | Impact |
|---|---|---|---|
| Keepalive MUST be sent | RDPEUDP2 3.1.1.3 | Suppressed after an 8 s gap | High, see 1 |
| SYN retransmitted 3 to 5 times | RDPEUDP 3.1.5.2 | 2 times (reproduced) | Medium, see 4 |
| Retransmit timer at least twice the round trip | RDPEUDP 3.1.6.1 | Not above 300 ms | Medium, see 3 |
| Loss detection by reordering | RDPEUDP2 3.1.1.2.3 | Missing | Medium, see 2 |
| Sender MUST implement congestion control | RDPEUDP 3.1.1.8, 3.1.5.3.2 (v1/v2) | None, a fixed 64 datagrams | Medium |
| On CN the sender MUST reduce its rate, then set CWR | RDPEUDP 3.1.1.8 (v1/v2) | Sets CWR without slowing down (reproduced: 64 in flight before and after) | Medium |
| Receiver MUST generate congestion notifications | RDPEUDP 3.1.5.3.3 (v1/v2) | Never sent | Low |
| MUST NOT exceed the advertised window | RDPEUDP 3.1.1.7 (v1/v2) | A window of 0 counts as unlimited, 64 sent (reproduced). A window of 10 is respected | Low |
| Datagrams outside the window MUST be discarded | RDPEUDP 3.1.5.3.3 (v1/v2) | Up to 32767 accepted against 64 advertised | Deliberate, Windows ignores the window |
| Soft-Sync only when both sides support it | RDPEDYC 3.1.5.3 | Without a server multitransport block the client keeps its own flags and assumes support (`gcc.c:2472-2485`). The server side handles the missing block (`gcc.c:697`) | Low |
| Tunnel data only after the Soft-Sync Response | RDPEDYC 3.1.5.3 | Channels switch before the response is sent (`drdynvc_main.c:2382`, `2404`), another thread can write in between (read) | Low |
| Bandwidth counted per measurement | RDPBCGR 3.2.5.14 | One counter shared by TCP and UDP, overlapping measurements are wrong (`autodetect.c:586-704`) | Low |
| Capability response names the client's highest version | RDPEDYC 3.2.3.1 | Echoes what the server sent, also above 3 | Low |
| Malformed or out-of-sequence data MUST end the static channel | RDPEDYC 3.1.5.2.4 | Only the dynamic channel closes, and a second first fragment replaces the first | Low, tolerant |
| Discard the reconnect cookie after a failed auto-reconnect (SHOULD) | RDPBCGR 3.2.5.6.1 | The status is only logged (`rdp.c:1123`) | Low |

The MTU rule is ambiguous. FreeRDP limits its payload by the `uUpStreamMtu` of the
SYN+ACK. [MS-RDPEUDP] 3.1.1.3 calls that the final negotiated value, but its
formula also uses the peer's downstream value. The smaller of the two is safe
either way.

### Conforming

Checked by reading and, where tests exist, by the test suite, not against a
Windows server:

- SYN layout, padding, version offer and cookie hash.
- v3 prefix byte swap, short packet padding, dummy packets, 16 bit wraparound,
  channel sequence numbers skipping 0, ACK vectors and DelayAckInfo.
- Tunnel header, Create Request and Response, subheaders, and TLS bound to the key
  of the main connection.
- S_OK only with Soft-Sync, E_ABORT when declining.
- Soft-Sync Response held back until the tunnel is up.
- Compressed dynamic channels with one context per channel, and the declared
  length checked on reassembly.
- Demand Active length checks, auto-reconnect cookie, heartbeat parsing and
  autodetect message formats.

## Other UDP findings

| Finding | Evidence | Severity |
|---|---|---|
| No backpressure: 100,000 of 100,000 sends accepted (119 MB queued) while the peer acknowledged nothing. `rdpudp.c:1136-1158` | Reproduced | Medium |
| The FreeRDP server waits 3.0 s at connect: it offers UDP without having a UDP listener. `peer.c:957-988` | Reproduced | Medium |
| A closed UDP port is noticed only after 3.0 s although the error arrives at once | Reproduced | Low |
| The peer's delayed ACK timeout is not limited | Read | Low |
| `multitransport.c:746-764` logs "ignoring" but returns failure, and a wrong request ID only warns. The request counter is shared by server peers without locking | Read | Low |
| The tunnel's TLS ignores the user's TLS settings: fixed ciphers and groups, minimum 1.2. `rdpemt.c:561-587` | Read | Low |

## Outside UDP

Fork code:

- The certificate request sent to the launcher does not say why it asks: no
  hostname mismatch, gateway or redirect flag. (Read, medium)
- `rdpudp.h:69`, `rdpemt.h:77`: a declaration was inserted between
  `WINPR_ATTR_NODISCARD` and its function, so the attribute applies to the wrong
  one. Compiler warnings confirm it.
- The launcher shutdown sets its flag without the mutex. No hit in 45,000 simulated
  shutdowns. (Low)
- `gdi.c`: declarations directly after `case` need C23.

Upstream code:

- Signal handlers take locks and log from signal context, which can deadlock.
  (Read)
- Undefined behaviour seen in the tests: misaligned access in `smartcard_pack.c`
  and `string.c`, null arguments in `file/generic.c`, a callback through the wrong
  function type in `PubSub.c:223`. (Low)
- `transport.c:2215` logs "Unsupported BIO_CTRL 73" as an error, 152 times in one
  connection.
- `drdynvc_process_create_request` leaks a buffer on one error path.

## Room for improvement

1. **Congestion control for uploads.** 64 datagrams per round trip cap uploads at
   about 6 Mbit/s at 100 ms. The server already sends receive timestamps in its
   ACKs, and FreeRDP skips them.
2. **Fall back to TCP** when the tunnel dies, instead of ending the session.
3. **Tests.** Nothing covers the v1/v2 data phase, round trip and timers,
   keepalives, `rdpemt`, `multitransport` or Soft-Sync. The loopback server in
   `TestRdpUdp.c` is enough for most of it.
4. **Efficiency.** One system call per datagram, about 20 idle wake-ups per second
   and 1.25 MB per connection object.
5. **A smaller SYN**, 1132 bytes, for paths that drop larger datagrams.
6. **Heartbeat.** The client ignores the missed heartbeat counts, which is allowed,
   but they would detect dead connections sooner.

## Scope

Run for this review, on Linux:

- The full test suite with working ASan and UBSan: 210 of 211 passed without
  memory errors. `TestConnect` failed because of the network of the test machine.
- `TestRdpUdp` and client connections under TSan, without reports.
- The SDL client with the fork's tests that build on Linux, all passed.
- Targeted reproductions against a loopback server.

Not covered:

- A Windows server, or a complete UDP tunnel end to end.
- The macOS launcher code at run time.
- `sdl_window.cpp`, the top bar, `sdl_disp.cpp` and about half of the
  `sdl_context.cpp` changes.
- Conformance of the graphics, clipboard, audio, licensing, gateway and smartcard
  protocols.

Specifications used: the protocol, timer and message sections of [MS-RDPEUDP],
[MS-RDPEUDP2], [MS-RDPEMT] and [MS-RDPEDYC], and the multitransport, autodetect,
reconnect, heartbeat and Demand Active parts of [MS-RDPBCGR].

[MS-RDPEUDP]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpeudp/
[MS-RDPEUDP2]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpeudp2/
[MS-RDPEMT]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpemt/
[MS-RDPEDYC]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpedyc/
[MS-RDPBCGR]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpbcgr/
