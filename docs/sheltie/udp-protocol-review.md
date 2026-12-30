# UDP transport and protocol conformance review

Reviewed: **2026-12-30**, at `3ca369a` (FreeRDP 3.33.0 plus the Sheltie patch
stack). The findings and their line numbers describe that commit. Most of them were
fixed right after it, each section says what changed. [Open](#open) lists what was
left as it is. None of the fixes was tested against a Windows server.

Evidence labels:

- **Reproduced**: run against a loopback server or a local build, and observed.
- **Read**: follows from the code, not triggered.

"MUST" and "SHOULD" quote the Microsoft Open Specifications. Windows 10 1809,
Server 2019 and later use the RDP-UDP2 data phase, called v3 below. The v1/v2
rules matter only for older servers. FreeRDP implements only the client side of
UDP.

Security-relevant findings in upstream code are left out on purpose. They need
private reporting, as [SECURITY.md](../../SECURITY.md) asks.

## Main findings

All of them come from upstream.

| # | Finding | Evidence | Status |
|---|---|---|---|
| 1 | The client goes silent after an 8 s network gap, then the server may drop the session | Reproduced | Fixed |
| 2 | Lost uploads recover slowly: a reported loss never triggers a resend | Reproduced | Fixed |
| 3 | Above 300 ms round trip every upload datagram is sent 2 to 3 times | Reproduced | Fixed |
| 4 | UDP setup gives up after 2 retransmissions, the specification requires at least 3 | Reproduced | Fixed |
| 5 | Sanitizer build options silently do nothing with Clang, CI presets included | Confirmed by CMake trace | Fixed |
| 6 | UDP is on by default although the comment says it needs a switch | Confirmed with the parser | Comment corrected |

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

**Fixed:** in that state the client sends a keepalive that acknowledges nothing, the
header of a data packet without the data. It is well-formed, but whether Windows
counts it as a sign of life still has to be checked.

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

**Fixed:** a datagram is resent at once when three later ones were acknowledged. The
first datagram heard after a silence resets the backoff, and the oldest waiting one
goes out right away. 600 chunks over a path that loses 20% in both directions take
0.5 s in the test instead of 9.6 s.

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

**Fixed:** the estimate starts with the round trip of the SYN exchange, and v3 also
measures resends, whose acknowledgements are unambiguous.

### 4. SYN attempts

`libfreerdp/core/rdpudp.c:133-138`

The comment says "Ten, a second apart" and explains that 4 attempts were too few
on a lossy line. The constant is 3, so the client sends 3 SYNs and fails after
3.0 s. [MS-RDPEUDP] 3.1.5.2 asks for three to five retransmissions, and Windows
does three at 800 ms. At the 43% loss named in the comment, about 8% of the setups
fail from lost SYNs alone.

**Fixed:** six attempts, the most that [MS-RDPEUDP] 3.1.5.4.1 allows. The last three
use the smallest MTU, for paths that drop larger datagrams.

### 5. Sanitizer options do nothing

`CMakeLists.txt:89`, `95`

`CompilerFlags` is included before `CompilerDetect`, so the compiler is not known
yet when the flags are chosen. With Clang, `WITH_SANITIZE_ADDRESS`,
`WITH_SANITIZE_MEMORY`, `WITH_SANITIZE_THREAD` and `WITH_NO_UNDEFINED` have no
effect. These presets in `ci/cmake-preloads` ask for ASan and do not get it when
they build with Clang: `config-macosx.txt:14`, `config-freebsd.txt:45`,
`config-qa.cmake:25`, `config-linux-all.txt:51`.

**Fixed:** the compiler is detected first, and the configuration fails when the
compiler cannot do what an option asks for. CI builds that use one of these presets
with Clang run with ASan for the first time now. They get slower and may report more.

### 6. UDP is on by default

`libfreerdp/core/settings.c:1102-1111`

The comment says a client uses UDP only with `/multitransport:udp`, but
`SupportMultitransportUdp` defaults to `TRUE`. The default flags also lack
Soft-Sync, which `/multitransport` adds.

**Comment corrected**, the default and the flags of clients are unchanged. Whether UDP
should be on by default, and with Soft-Sync, is still to be decided.

## Protocol conformance

### Deviations

| Rule | Specification | FreeRDP at `3ca369a` | Impact | Status |
|---|---|---|---|---|
| Keepalive MUST be sent | RDPEUDP2 3.1.1.3 | Suppressed after an 8 s gap | High, see 1 | Fixed |
| SYN retransmitted 3 to 5 times | RDPEUDP 3.1.5.2 | 2 times (reproduced) | Medium, see 4 | Fixed |
| Retransmit timer at least twice the round trip | RDPEUDP 3.1.6.1 | Not above 300 ms | Medium, see 3 | Fixed |
| Loss detection by reordering | RDPEUDP2 3.1.1.2.3 | Missing | Medium, see 2 | Fixed |
| Sender MUST implement congestion control | RDPEUDP 3.1.1.8, 3.1.5.3.2 (v1/v2) | None, a fixed 64 datagrams | Medium | Fixed |
| On CN the sender MUST reduce its rate, then set CWR | RDPEUDP 3.1.1.8 (v1/v2) | Sets CWR without slowing down (reproduced: 64 in flight before and after) | Medium | Fixed |
| Receiver MUST generate congestion notifications | RDPEUDP 3.1.5.3.3 (v1/v2) | Never sent | Low | Fixed |
| MUST NOT exceed the advertised window | RDPEUDP 3.1.1.7 (v1/v2) | A window of 0 counts as unlimited, 64 sent (reproduced). A window of 10 is respected | Low | Fixed |
| Datagrams outside the window MUST be discarded | RDPEUDP 3.1.5.3.3 (v1/v2) | Up to 32767 accepted against 64 advertised | Deliberate, Windows ignores the window | Kept on purpose |
| Soft-Sync only when both sides support it | RDPEDYC 3.1.5.3 | Without a server multitransport block the client keeps its own flags and assumes support (`gcc.c:2472-2485`). The server side handles the missing block (`gcc.c:697`) | Low | Fixed |
| Tunnel data only after the Soft-Sync Response | RDPEDYC 3.1.5.3 | Channels switch before the response is sent (`drdynvc_main.c:2382`, `2404`), another thread can write in between (read) | Low | Fixed |
| Bandwidth counted per measurement | RDPBCGR 3.2.5.14 | One counter shared by TCP and UDP, overlapping measurements are wrong (`autodetect.c:586-704`) | Low | Fixed |
| Capability response names the client's highest version | RDPEDYC 3.2.3.1 | Echoes what the server sent, also above 3 | Low | Fixed |
| Malformed or out-of-sequence data MUST end the static channel | RDPEDYC 3.1.5.2.4 | Only the dynamic channel closes, and a second first fragment replaces the first | Low, tolerant | Kept on purpose |
| Discard the reconnect cookie after a failed auto-reconnect (SHOULD) | RDPBCGR 3.2.5.6.1 | The status is only logged (`rdp.c:1123`) | Low | Fixed |

The MTU rule is ambiguous. FreeRDP limits its payload by the `uUpStreamMtu` of the
SYN+ACK. [MS-RDPEUDP] 3.1.1.3 calls that the final negotiated value, but its
formula also uses the peer's downstream value. The smaller of the two is safe
either way, and is what it uses now.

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

| Finding | Evidence | Severity | Status |
|---|---|---|---|
| No backpressure: 100,000 of 100,000 sends accepted (119 MB queued) while the peer acknowledged nothing. `rdpudp.c:1136-1158` | Reproduced | Medium | Fixed: a channel waits while more than 128 datagrams are queued |
| The FreeRDP server waits 3.0 s at connect: it offers UDP without having a UDP listener. `peer.c:957-988` | Reproduced | Medium | Fixed: servers offer UDP only when the application sets `MultitransportFlags`. The proxy no longer asks for it either |
| A closed UDP port is noticed only after 3.0 s although the error arrives at once | Reproduced | Low | Fixed: after 1 s |
| The peer's delayed ACK timeout is not limited | Read | Low | Fixed: 200 ms at most |
| `multitransport.c:746-764` logs "ignoring" but returns failure, and a wrong request ID only warns. The request counter is shared by server peers without locking | Read | Low | Fixed |
| The tunnel's TLS ignores the user's TLS settings: fixed ciphers and groups, minimum 1.2. `rdpemt.c:561-587` | Read | Low | Fixed: versions, security level and cipher list apply. A session limited to less than TLS 1.2 gets no tunnel |

## Outside UDP

Fork code, all fixed:

- The launcher's filter for additional arguments compared the names as written, so
  aliases such as `/gw` and other spellings of blocked options passed. It also missed
  `/endpointfedauth`, `/sspi-module`, `/rdp2tcp` and `/vc:rdp2tcp`. A saved connection
  that uses one of these no longer starts.
- The certificate request sent to the launcher did not say why it asks. It has the
  fields `hostnameMismatch`, `gateway` and `redirect` now, see
  [launcher-bridge.md](../../client/SDL/SDL3/launcher-bridge.md).
- The launcher shutdown set its flag without the mutex, and the client could hang at
  the end of a session. The first version of this review called it unlikely. That was
  wrong: the existing transport test hung in 6 of 12 runs on Linux, and in none of 40
  after the fix.
- `rdpudp.h:69`, `rdpemt.h:77`: a declaration was inserted between
  `WINPR_ATTR_NODISCARD` and its function, so the attribute applied to the wrong one.
- `gdi.c`: declarations directly after `case` need C23.

Upstream code, fixed unless noted:

- Signal handlers took locks and logged from signal context, which can deadlock. The
  cleanup runs in a thread now. `freerdp_del_signal_cleanup_handler` also lost an entry
  that it should have kept.
- Undefined behaviour seen in the tests: misaligned access in `smartcard_pack.c` and
  `string.c`, null arguments in `file/generic.c`. The callback through the wrong
  function type in `PubSub.c:223` is left, the types are public API.
- `transport.c:2215` logged "Unsupported BIO_CTRL 73" as an error, 152 times in one
  connection.
- `drdynvc_process_create_request` leaked a buffer on one error path.
- WinPR's `InterlockedExchange` was not atomic and could drop the new value, and the
  timer thread shared a flag and its ids without synchronization. Found while fixing
  the others.

## Open

1. **Check the fixes against Windows**, above all the keepalive without an
   acknowledgement (1) and the new sending behaviour.
2. **Default for UDP** in clients, see 6.
3. **Fall back to TCP** when the tunnel dies, instead of ending the session. Soft-Sync
   only moves channels from TCP to UDP, so this needs a reconnect.
4. **Efficiency.** One system call per datagram, about 20 idle wake-ups per second
   and 1.25 MB per connection object.
5. **Uploads on fast, distant paths.** At most 64 datagrams per round trip are about
   6 Mbit/s at 100 ms. The congestion window stays within that. The server already
   sends receive timestamps in its ACKs, and FreeRDP skips them.
6. **Heartbeat.** The client ignores the missed heartbeat counts, which is allowed,
   but they would detect dead connections sooner.
7. **Test on macOS.** The launcher tests ran on Linux, with replacements for the Apple
   frameworks.

## Tests

| Test | Covers |
|---|---|
| `TestRdpUdp` (extended) | Loss, outages, round trip, congestion, windows, SYN, keepalive, for v1/v2 and v3 |
| `TestRdpEmt` | Tunnel and its TLS against a loopback server, held back senders |
| `TestMultitransport` | Negotiation, unexpected responses, bandwidth, reconnect cookie |
| `TestDrdynvcSoftSync` | Order of the Soft-Sync Response and channel data, capability version |
| `TestSignal` | Cleanup handlers |
| `TestInterlockedAccess` (extended) | Concurrent `InterlockedExchange` |
| `TestSDLLauncherArguments`, `TestSDLLauncherTransport` (extended) | Argument filter, certificate request, shutdown |

## Scope

Run for the review itself, before the fixes, on Linux:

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
