<!-- SPDX-License-Identifier: MIT. Copyright (c) 2026 Ashish kumar Verma. -->

**DESIGN & VERIFICATION PLAN**

# Full TCP for the S32K344

*What gets built, in what order, and — written down before any of it is written — how each part is proven, and what would make it fail.*

## 1. Scope, stated as MUSTs

"Full TCP" is not one thing. This is the set this implementation commits to, each item tagged by what happens if it is wrong, and the items it deliberately leaves out named alongside so their absence is a decision and not an omission.

| Capability | Authority |  | Why it is in or out |
|---|---|---|---|
| All eleven states, active and passive open, active and passive close, TIME-WAIT | `RFC 9293 §3.3, §3.6` | **must** | The spike had six. A station that can only be connected to is half a TCP. |
| Retransmission with adaptive RTO, Karn's rule, exponential backoff, give-up after N | `RFC 6298` | **must** | The thing the spike structurally could not do. The entire reason for owned buffers. |
| Sliding send window bounded by min(cwnd, peer window) | `RFC 9293 §3.8` | **must** | More than one segment in flight, or throughput is one RTT per segment. |
| Receiver window = free space in the receive ring; window updates | `RFC 9293 §3.8.6` | **must** | Real flow control. The spike advertised a constant and hoped. |
| Zero-window probing (persist timer) | `RFC 9293 §3.8.6.1` | **must** | Without it a peer that closes its window and then reopens it silently deadlocks the sender. |
| Slow start, congestion avoidance, fast retransmit, fast recovery | `RFC 5681` | **must** | A sender without congestion control is a network hazard, and fast retransmit is most of loss recovery in practice. |
| One out-of-order segment held for reassembly | `RFC 9293 §3.10.7.4` | **must** | Covers the single-loss case, which is nearly all of them. A second non-contiguous segment is dropped and retransmitted — legal, just slower. |
| MSS option, sent and parsed | `RFC 9293 §3.7.1` | **must** | MUST-14. Also what lets segments be 1460 bytes instead of 536. |
| Nagle's algorithm, per-connection switchable | `RFC 896, RFC 9293 §3.7.4` | **should** | SHLD-7. On by default, because that is what peers expect. |
| Multiple simultaneous connections, fixed pool | `—` | **must** | Configurable count. Static, like everything else here. |
| Delayed ACK | `RFC 9293 §3.8.6.3` | **out** | SHLD-18, not a MUST. Every data segment is acknowledged at once — permitted, and it removes the Nagle-vs-delayed-ACK stall from our side entirely. |
| Window scaling, SACK, timestamps / PAWS | `RFC 7323, RFC 2018` | **out** | All degrade cleanly when unanswered. Windows here never exceed 64 KB, and sequence wrap at 100 Mbit/s takes minutes, not milliseconds. |
| Urgent pointer | `RFC 9293 §3.8.5` | **out** | MUST-30/31 on paper; unused by any modern application. Documented deviation. |
| Unpredictable ISNs | `RFC 6528` | **out** | No entropy source on this board. Uniqueness across MSL (MUST-8) is met; secrecy is not. Same honest note as the spike. |
| Keepalive | `RFC 9293 §3.8.4` | **out** | MAY. An idle connection stays up indefinitely, which is what the RFC prefers. |

## 2. The architecture change: owned buffers

Every prior layer borrows. A callback gets a pointer into the live DMA descriptor and it dies on return; a transmit buffer is lent by the MAC and handed to the DMA with no way back. TCP cannot live on that: a retransmission is by definition a second look at data already sent, and reassembly is holding data the application has not been given yet.

So each connection owns two byte rings, statically allocated from a pool sized by the connection count. No per-segment allocation, no linked lists, no fragmentation — the classic BSD arrangement, and the reason it is classic is that its memory use is known at link time.

![A connection's send ring holds bytes from SND.UNA through queued-but-unsent data; segments are cut from it and retransmission re-reads from SND.UNA. The receive ring holds in-order bytes awaiting the application, and its free space is the advertised window.](img/tcp-design-fig01.svg)

*Figure 1. The send ring is the retransmission queue: nothing is copied per segment, and "retransmit" is a second read of the same bytes. The receive ring's free space is the window — **the number in the header is measured, not chosen.***

Memory per connection at the defaults: 2 KB send + 2 KB receive + one MSS out-of-order slot + the control block, about 5.7 KB. Two connections is under 12 KB of a 512 KB part.

### The interface follows from the buffers

The spike pushed data into a callback because it had nowhere to keep it. With a receive ring the natural interface is a pull: the application is *told* data is available and *reads* what it wants, when it wants. The window then means exactly what it says.

| `Function` | Does |
|---|---|
| `Eth_Tcp_Listen(port, cb)` | Accept on a port. New connections arrive as `ACCEPTED` events with a connection handle. |
| `Eth_Tcp_Connect(ip, port, cb, &conn)` | Active open. `CONNECTED` or `CONNECT_FAILED` follows. |
| `Eth_Tcp_Send(conn, data, len, &queued)` | Copy into the send ring; may queue fewer than asked. `SENT` fires when space frees. |
| `Eth_Tcp_Recv(conn, buf, len, &got)` | Drain the receive ring. `DATA` fires when there is something to drain. |
| `Eth_Tcp_Close(conn)` | Active close: FIN after queued data. Legal from ESTABLISHED. `CLOSED` when TIME-WAIT expires. |
| `Eth_Tcp_Abort(conn)` | RST now, block freed now. |
| `Eth_Tcp_SetNoDelay(conn, bool)` | Nagle off for request/response traffic. |

## 3. The state machine, complete

![All eleven TCP states with transitions: LISTEN and SYN-SENT leading to SYN-RECEIVED and ESTABLISHED; passive close through CLOSE-WAIT and LAST-ACK; active close through FIN-WAIT-1, FIN-WAIT-2 or CLOSING, into TIME-WAIT, then CLOSED.](img/tcp-design-fig02.svg)

*Figure 2. Copper is what the spike could not do (open a connection); blue is what it could not do (close one first). **TIME-WAIT is the price of closing first** — the block is held 2·MSL so a late duplicate cannot corrupt a new connection on the same four-tuple.*

## 4. Verification criteria — written before the code

Three tiers, and a rule for each: a test must be able to fail, and the thing it measures must be outside the thing it tests wherever that is possible.

### Tier A — conformance, on the board, no cable

The spike's self test grows from 18 cases to the set below. The emitter stays in capture mode so every segment the stack *would* send is inspected; the test clock is injectable so timers can be driven without waiting. Each case asserts state, counters, and the captured segment.

| `#` | Case | Passes when | A bug looks like |
|---|---|---|---|
| `A1` | Active open | SYN out with MSS 1460; SYN-ACK in → ESTABLISHED, ACK out, `CONNECTED` | No MSS option; ACK ≠ IRS+1 |
| `A2` | Active close, peer ACKs then FINs | FIN-WAIT-1 → FIN-WAIT-2 → TIME-WAIT; clock +2·MSL → CLOSED | Block freed before 2·MSL |
| `A3` | Simultaneous close | FIN in during FIN-WAIT-1 → CLOSING → TIME-WAIT | Lands in CLOSE-WAIT |
| `A4` | Retransmit on RTO | Send, no ACK, clock +RTO → identical segment re-emitted, RTO doubled | Different SEQ, or no second emission |
| `A5` | Give up | SYN retried N times with no answer → `CONNECT_FAILED`, block freed (no RST: there is no connection to reset) | Retries for ever |
| `A6` | RTO arithmetic | Fed R = 100, 200, 2000 ms: scaled SRTT/RTTVAR and RTO equal the hand-computed RFC 6298 values (800/200/1000, 900/250, 2788/2076/2424) | Any of them differs |
| `A7` | Karn | ACK of a retransmitted segment produces no RTT sample | SRTT moves |
| `A8` | Sliding window | Queue 3·MSS with cwnd ≥ 3·MSS → three segments in flight before any ACK | One segment, then wait |
| `A9` | Partial ACK | ACK covering 1½ segments frees exactly that many ring bytes | Off-by-segment |
| `A10` | Receiver window | Fill ring without Recv → advertised window reaches 0; Recv → window-update ACK out | Window advertised past the ring |
| `A11` | Persist | Peer window 0 with data queued: clock +persist → 1-byte probe out; window opens → data flows | Silence for ever |
| `A12` | Out of order | Segment 2 before 1 → held, dup ACK out whose window is smaller by the held length; 1 arrives → both delivered, ACK = end of 2 | Segment 2 lost, delivered twice, or its space promised to new data |
| `A13` | Fast retransmit | 3 dup ACKs → immediate retransmit of SND.UNA, cwnd = ssthresh + 3·MSS | Waits for RTO |
| `A14` | Slow start → avoidance | cwnd doubles per RTT to ssthresh, then grows ≈1 MSS per RTT | Linear from the start, or unbounded |
| `A15` | Nagle | Small write with data unacked → held; ACK → flushed. NoDelay → sent at once | Small segments stream out regardless |
| `A16` | MSS negotiation | Peer SYN with MSS 1000 → our segments ≤ 1000; none → 536 | Segments larger than the peer said |
| `A17` | Two connections | Interleaved segments to two blocks stay independent | Cross-talk |
| `A18` | Pool exhausted | SYN with every block busy → RST out, listener untouched | Existing connection clobbered |
| `A19` | TIME-WAIT absorbs a duplicate FIN | Re-ACK, timer restarted, state unchanged | Block freed early |
| `A20` | Sequence wrap | ISN = 2³²−100, transfer 300 bytes across the wrap, all correct | Data after the wrap rejected |
| `A21` | Spike regression | Handshake with MSS option and verified checksum; bad checksum and bad data offset dropped silently; stray ACK in LISTEN gets `<SEQ=SEG.ACK><CTL=RST>` | — |
| `A22` | RST validation (RFC 5961 §3.2) **added during B3** | RST inside the window but not at RCV.NXT → challenge ACK, connection lives; RST at RCV.NXT → `ABORTED` | Any in-window RST kills the connection |
| `A23` | RST in TIME-WAIT (RFC 1337) **added during B3** | Ignored; block stays until 2·MSL | TIME-WAIT assassinated |

### Tier B — interoperability, against Windows on the cable

| `#` | Case | Passes when |
|---|---|---|
| `B1` | Echo, 1 to 8192 bytes | Byte-exact. Now multi-segment with a real window. |
| `B2` | Bulk, 256 KB each way | Byte-exact, throughput recorded, zero retransmits on a clean cable. |
| `B3` | Board closes first | Windows sees a clean EOF; board sits in FIN-WAIT-2 while the host holds its side, reaches TIME-WAIT on the host's FIN, ignores the RSTs Windows adds, and frees on schedule. |
| `B4` | Board as client | Triggered over UDP, the board connects to a PowerShell listener, sends, receives, closes. |
| `B5` | Two clients at once | Both byte-exact, neither starved. |
| `B6` | Idle 90 s, then data | Still connected — no spurious abort. (The spike aborted at 30 s; a TCP must not.) |
| `B7` | SYN flood, 300 connections in 10 s | Every one either serves or refuses; the pool is never wedged afterwards. |

### Tier C — under loss, the part no clean cable can show

> [!NOTE]
> **The problem, and the answer**
>
> Every retransmission path runs only when a segment is lost. This bench loses nothing, and there is no loss injector on the laptop. So the board injects its own: a test hook, off in the shipped configuration, that **silently discards every Nth segment** in either direction. The other end is a real Windows stack. That is a genuine loss test with a genuine peer — the board's RTO, fast retransmit and reassembly are exercised against an implementation that has been doing this for thirty years.

| `#` | Case | Passes when |
|---|---|---|
| `C1` | Drop 1 in 20 outbound, 256 KB transfer | Byte-exact at the far end; `retransmits` > 0; completes. |
| `C2` | Drop 1 in 20 inbound, 256 KB transfer | Byte-exact on the board; `dupAcksSent` and `oooHeld` > 0. |
| `C3` | Drop 1 in 5 both ways | Still completes; RTO backs off and recovers; no abort. |
| `C4` | Drop the SYN-ACK | Client's SYN retransmit completes the handshake. |
| `C5` | Drop our FIN | Retransmitted on RTO; close completes. |

### Negative controls

Three, one per tier, each a single deliberate defect that must make its tier fail. If a tier still passes with the defect in place, that tier's oracle is broken and its results are void.

- **A** Delete the RTO doubling → A4 fails on the second expiry.
- **B** Advertise a constant window regardless of ring space → A10 and A12 fail. *Predicted to fail B2 as well; it did not* — see the outcome below.
- **C** Disable retransmission entirely → C1 stalls and aborts. If it completes, loss is not being injected.

### Static, always

Zero warnings under `-Wall -Wextra -Wconversion -Wshadow` in both trees; cppcheck exit 0; Doxygen 0 warnings; every configuration combination builds or explains why it cannot; `.text` compared before and after any comment-only change.

## 5. Build order — each phase ends on hardware

#### P1: Owned buffers and the pool

Rings, the connection table, the pull API. Retrofit the spike's passive path onto it. Nothing new on the wire yet.

> Gate: **B1** as before, **A21** — the spike's own tests still pass on the new plumbing.

#### P2: Retransmission

RTO estimator, Karn, backoff, give-up. The loss injector. A window bigger than one segment so retransmission has something to do.

> Gate: **A4–A9**, **C1**, negative control C.

#### P3: Every state

Active open, active close, CLOSING, TIME-WAIT, simultaneous open. The UDP-triggered client for the wire test.

> Gate: **A1–A3**, **A19**, **B3–B4**, **C4–C5**.

#### P4: Windows and congestion

Receiver window from the ring, persist, out-of-order slot, fast retransmit and recovery, slow start, Nagle, MSS option.

> Gate: **A10–A16**, **B2**, **C2–C3**, negative control B.

#### P5: Concurrency and endurance

Multiple connections, pool exhaustion, the flood, the long idle.

> Gate: **A17–A18**, **A20**, **B5–B7**.

> **Nothing is reported as done until its gate has run on the board. The self test runs on every boot; the wire tests are a script; the loss tests need one UDP command to arm the injector.**

## 6. Outcome — what ran, and what it changed

Everything below ran on the FRDM-A-S32K344 against Windows 10 over the cable, on 10 September 2026, with the firmware whose `.text` is the one shipped. Counters are the board's own, read over the UDP control port; the host side is PowerShell `TcpClient` and byte comparison with `SequenceEqual`.

| `Tier` | Result | Numbers worth keeping |
|---|---|---|
| `A` | **23 of 23 pass** on every boot | Cases A1–A23 as tabled above, in the order the file runs them. `tcpSelfTestCase = 0`. |
| `B1` | pass | 15 sizes from 1 to 8192, byte-exact; 8192 bytes round trip in 28 ms. |
| `B2` | pass | 256 KB each way in 0.93 s: 549 KB/s aggregate; retransmits 0, duplicate ACKs 0, MAC drops 0. |
| `B3` | pass | FIN-WAIT-2 during the half-close, TIME-WAIT after the host's FIN, both of Windows' subsequent RSTs ignored, `timeWaitExpired` incremented at 2·MSL = 60 s. |
| `B4` | pass | Board connects to a PowerShell listener within 5 ms of the UDP trigger, greets, echoes, closes on the host's FIN. |
| `B5` | pass | Two clients, 64 KB each, interleaved, both byte-exact, 1.9 s. |
| `B6` | pass | 90 s idle, then 3000 bytes echoed; no abort, RTO still 1000 ms. |
| `B7` | pass | 300 connections in 10 batches: 20 served, 280 refused, 0 unresolved; 1400 SYNs answered with RST because Windows re-sends a refused SYN four more times; a third connection with both blocks held is refused in 2 s; both held connections and a fresh one still echo. |
| `C1` | pass | 1 in 20 outbound dropped, 256 KB: 16 losses, all repaired by fast retransmit, 0 RTO expiries, 0.95 s. |
| `C2` | pass | 1 in 20 inbound dropped, 256 KB: 64 duplicate ACKs sent, 17 segments held out of order, 4.5 s. |
| `C3` | pass | 1 in 5 both ways, 64 KB: 15 RTO retransmissions with 15 backoffs, 5 fast retransmits, no abort, 52 s. |
| `C4` | pass | SYN-ACK dropped: handshake completes in 3.0 s after the host's second SYN and our own RTO retransmission. |
| `C5` | pass | Our FIN dropped twice: LAST-ACK held, FIN retransmitted on RTO, clean close counted, block freed. |
| `NC-A` | discriminates | Without RTO doubling, Tier A fails at case 4. |
| `NC-B` | discriminates in A, **not in B** | With a constant window, Tier A fails at case 12. B2 still passed byte-exact with zero ring-full discards, because the echo application drains the ring as fast as the wire fills it — the window is only ever over-promised when the application is slower than the network. A wire test of the window needs a deliberately slow reader; the self test is the oracle that holds. |
| `NC-C` | discriminates | With retransmission disabled, Tier A fails at case 4 and C1 stalls: 17 duplicate ACKs from the host, nothing resent, the host resets the connection after 20 s. |

### What the tests changed in the code

Each of these is a defect the plan above did not foresee and a test found. They are listed because they are the point of writing the criteria first.

- **A8 could not queue three segments.** The design put 2 KB rings on each connection; three 1460-byte segments need more than that, and a ring of one segment would have made every transfer stop-and-wait. The rings are 8 KB each.
- **The zero-window probe advanced SND.NXT.** A peer that discards the probe octet would then have seen a one-octet hole. BSD solves this with SND.MAX; so does this stack now: the probe is recorded in SND.MAX only, acceptability is judged against SND.MAX, and SND.NXT is pulled up if the peer takes the octet.
- **A FIN could not enter a zero window.** A bare FIN is how the peer learns nothing more is coming; it now goes regardless of the window, as BSD does.
- **A 0 ms RTT sample looked like no sample.** On a 1 kHz tick a LAN round trip is often 0; the estimator now carries a validity flag.
- **Every small `Recv` sent a window update.** Now only when the window was closed or has grown by min(MSS, buffer/2), RFC 9293 §3.8.6.2.2; smaller changes ride the next data ACK.
- **B3 found two RFCs missing.** Windows, closing a socket in CLOSE-WAIT, puts a RST on the wire as well as its FIN — sometimes one sequence number past the FIN, sometimes exactly at RCV.NXT. The first must be answered with a challenge ACK (RFC 5961 §3.2), and the RSTs that follow in TIME-WAIT must be ignored (RFC 1337). Both are implemented and are cases A22 and A23.
- **C3 found the window promising the out-of-order slot's space.** A segment held aside is not in the ring until the gap closes; the window advertised while it is held is now smaller by its length (asserted in A12).
- **The MAC dropped 300 frames per 256 KB on a clean cable.** The receive descriptor ring was four entries; Windows sends six back-to-back at 125 µs each. It is sixteen now (transmit: eight), and the drop counter is zero on the same transfer. This, not TCP, was the throughput ceiling the spike had seen as `rxTrimmed`.
- **The S32DS project's stack was 4 KB.** A segment in, its DATA callback, the echo's Send, Output and Emit nest two segment-sized locals; both linker scripts now reserve 16 KB.

### What the host does that the RFC does not say

- A refused SYN is re-sent by Windows every 500 ms, four more times, before `ConnectionRefused` is reported — about 2 s. A test that waits 400 ms for a refusal will call it a timeout.
- `TcpClient.Close()` from CLOSE-WAIT emits FIN and RST; `Shutdown(Send)` emits only the FIN. B3 uses the latter first so that the path under test is deterministic, then closes fully to exercise RFC 1337 on the wire.
- With a pool of two and MSL 30 s, B3 cannot run twice within a minute: the block is legitimately in TIME-WAIT.

Copyright (c) 2026 Ashish kumar Verma. Released under the MIT license.
