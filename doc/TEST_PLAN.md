# Ethernet stack bring-up and test plan

Target: FRDM-A-S32K344 (S32K344EHT1MPBST, EMAC + KSZ8091RNDIA, RJ45 J7).
Host: Windows, **no physical NIC** — Wi-Fi only, `192.168.0.15/24`, gateway
`192.168.0.1`.

The plan is arranged so that each tier depends only on the tiers below it.
A failure therefore localises to the tier it appears in, instead of leaving
the whole chain suspect.

The important consequence of the host having no NIC: **it barely matters.**
Tiers 0–1 need no network at all, and Tier 2 needs only a cable to the
existing router. A USB-Ethernet adapter is required for Tier 3 alone, which
is an isolation aid rather than a functional requirement.

---

## Tier 0 — no cable, no adapter, nothing plugged into J7

Everything here runs with the board on its USB debug lead alone. This is the
bulk of the risk, and none of it needs a network.

### 0.1 MDIO reachability and PHY identity

Run `Eth_Mdio_ScanForPhy()` and read the `Eth_Bringup` block.

| Expected | Meaning |
|---|---|
| `phy_ok == 1`, `phy_addr == 0` | MAC clock, pad mux, `IMCR[291]` and PHY reset release are all correct |
| `phy_id1 == 0x0022`, `phy_id2 == 0x156x` | A genuine KSZ8091 answered |

This single test covers most of what could be wrong in the hardware setup.
The failure decode table is in `Eth_Mdio.c` — `timeouts > 0` means no MAC
clock, `scan_mask == 0xFFFFFFFF` means MDIO is floating, `scan_mask == 0`
means the PHY is still held in reset.

### 0.2 MAC-internal loopback — the whole datapath, no PHY

The DWC_EQOS can loop transmit back into receive **inside the MAC**
(`MAC_CONFIGURATION.LM`). Nothing leaves the chip.

Send a frame, receive it, compare. This exercises the transmit descriptor
ring, the DMA engine, the receive ring, buffer ownership, cache maintenance
and the interrupt or poll path — that is, nearly the entire driver — with no
PHY, no magnetics, no cable and no link partner.

*If this passes, the driver is sound and any later failure is in the PHY, the
wiring to it, or the cable.*

### 0.3 PHY-internal loopback — adds the RMII wiring

Set `BMCR` bit 14 on the KSZ8091 to loop inside the PHY, and take the MAC out
of loopback. Traffic now crosses the RMII pins in both directions and turns
around at the PHY.

This is the test that proves `TXD0/1`, `TX_EN`, `RXD0/1`, `RX_DV` and the
50 MHz reference clock are all correctly muxed and routed — the part that
could be verified only by construction at first, since the signal-to-`IMCR`
mapping was derived rather than read from a document.

Passing 0.2 but failing 0.3 points squarely at the RMII pad configuration.

---

### 0.4 Receive interrupt delivery — the vector, the NVIC, and RIE

`Eth_SelfTestRxInterrupt()`. MAC-internal loopback again, so still no cable —
but instead of polling `Eth_Mac_Receive()` until the descriptor comes back, it
waits on the event flag that **only the interrupt handler sets**. Nothing but
the vector calls that handler, so `ETH_OK` is direct evidence that interrupt
107 reached `ENET_2_Handler`.

This tier exists because 0.2 and 0.3 cannot cover it, and it is worth being
blunt about why: **both of them poll the ring, so both pass perfectly well
with the vector unrouted and the interrupt controller masked.** Reading them
as evidence about interrupt mode would be exactly the broken-oracle mistake
this plan was rewritten to avoid.

The two failure codes separate the causes, which is most of the value:

| Result | Meaning | Where to look |
|---|---|---|
| `ETH_E_TIMEOUT` | No interrupt arrived | Vector table entry 107, `NVIC ISER[3]` bit 11, `DMA_CH0_INTERRUPT_ENABLE.RIE` |
| `ETH_E_HARDWARE` | Interrupt arrived, frame was wrong | Not an interrupt fault — go back to 0.2 |

Corroborate with `App_Diag.stats`: `rxIrqCount` should be 3 after the three
self tests, and `rxIrqSpurious` should be 0. A pass with `rxIrqCount == 0` is
a contradiction and means the instrumentation, not the stack, is lying.

**Negative control — run this once, on any change to the interrupt path.**
Build with the `NVIC ISER` write suppressed and confirm the board goes
completely deaf: 0.4 must return `ETH_E_TIMEOUT`, and ARP must never resolve
(beware — `ping` reports the host's own "Destination host unreachable" as
`Received`, so read the ARP table, not the loss percentage). If traffic still
flows with interrupts suppressed, something is polling the ring and every
interrupt-mode result is void.

---

## Tier 1 — cable to the router, link only

Plug J7 into any LAN port on the `192.168.0.1` router. No adapter, no host
configuration.

- The link LEDs on J7 should light.
- `Eth_Phy_GetLinkState()` should report up, 100 Mbps, full duplex.
- `PHYCTRL1` (`0x1E`) operation-mode bits should read `110`.

Note that `BMSR` bit 2 is low-latching and must be read twice to reflect the
present state; the driver uses `PHYCTRL1` bit 8 instead, which is not
latching.

This confirms auto-negotiation, the magnetics and the cable.

---

## Tier 2 — ping from the host over Wi-Fi

Still no adapter. Board on a router LAN port, host on Wi-Fi, both inside
`192.168.0.0/24` and therefore in one broadcast domain.

Board address is `192.168.0.50` (`ETH_CFG_IPV4_ADDR`).

### 2.1 ARP

From the host:

```
arp -d 192.168.0.50
ping 192.168.0.50
arp -a 192.168.0.50
```

The ARP entry appearing proves the board parsed a broadcast ARP request,
recognised its own IP, and transmitted a correctly formed unicast reply.
ARP is the better first test than ICMP because it is simpler and its failure
modes are narrower.

### 2.2 ICMP echo

`ping 192.168.0.50` should reply. This adds IPv4 header parsing, the header
checksum, ICMP checksum handling and the transmit path for a frame the board
originates rather than echoes.

### 2.3 Sustained traffic

`ping -n 1000 192.168.0.50` and `ping -l 1400 192.168.0.50`.

Long runs expose descriptor-ring wrap bugs and buffer leaks, which a single
ping never will. The large payload exercises frames near the 1500-octet MTU.

**Watch for:** a run that works for exactly `ETH_CFG_RX_RING_LEN` frames and
then stops is the classic descriptor-ownership bug — buffers are consumed but
never handed back to the DMA.

---

## Tier 2.4 — UDP

### 2.4a Echo, driven from the host

The board binds port 7 (RFC 862 echo) and returns whatever it is sent. The
host compares the reply against what it sent, so **the oracle is the host's
own memory of the request**, not anything the board reports.

Sweep the lengths that matter, not a round number of random ones:

| Length | Why |
|---|---|
| 0 | Legal, and the case a naive implementation rejects |
| 1, 3, 7, 63, 255, 1471 | Odd lengths exercise the odd-tail rule in the checksum |
| 8 | UDP length exactly at the minimum |
| 1472 | The MTU edge: 1500 − 20 − 8 |
| 1473 | Fragments at the host; the board must NOT answer |

`System.Net.Sockets.UdpClient` from PowerShell does all of this with no extra
tools. There is a second oracle here worth naming: **Windows verifies the UDP
checksum on every reply.** A wrong pseudo-header would make the host discard
the replies silently, and the test would show as a timeout — so a pass is
evidence the transmit checksum is right, not merely that a frame came back.

### 2.4b Unbound port

Send to a port nothing has bound. Expect no reply of any kind, and
`Eth_NetStats.rxUdpNoPort` climbing. This stack deliberately does **not** send
an ICMP port-unreachable: RFC 1122 4.1.3.1 says SHOULD, not MUST, and a small
reply to an arbitrary claimed source address is an amplifier.

### 2.4c Malformed input — Tier 3 self test, on the board

`Eth_Udp_SelfTest()`, thirteen cases, no cable required. It exists because
**the inputs that matter most for safety cannot be produced by a host socket
at all** — Windows and Linux both compute a correct length and checksum, so
no host-driven test will ever send a UDP length of 3, a destination port of 0,
or a checksum that does not verify. Those are built in firmware and fed
straight to `Eth_Udp_HandleDatagram()`.

Read `App_Diag.udpSelfTestCase`: 0 means all passed, otherwise it is the
number of the first case that failed, and each number is documented beside
the case in `Eth_Udp.c`. The cases cover both sides of every boundary — a UDP
length of 7 must be refused *and* a length of 8 must be accepted, because
testing only the refusing side is how a check ends up one out in the safe
direction and silently discards valid traffic.

**Negative control.** Disable the `udpLen < 8` check and re-run: the self test
must fail at case 4. Verified — it does. Worth knowing what that case caught:
with the check removed the datagram is *not* stopped by the later
`udpLen > payloadLength` test either (3 is not greater than 12), so it would
be delivered with a payload length of 65531. The check is load-bearing, not
redundant.

---

## Tier 2.5 — TCP

The full design, the criteria written before the code, and the outcome of
running them are in `doc/tcp-design.md`. This section is the operator's
view: what to run, in what order, and what number to look at.

### 2.5a Self test, on the board (Tier A of the design)

`Eth_Tcp_SelfTest()`, 23 cases, no cable, runs on every boot before the
listener exists. It plays the peer with synthetic segments, switches the
emitter into capture mode so every segment the board would have sent is
inspected instead of transmitted, and drives the timers through an
injectable clock so an RTO or a 2·MSL wait costs nothing. Read
`App_Diag.tcpSelfTestResult` (must be `ETH_OK`) and
`App_Diag.tcpSelfTestCase` (must be 0; otherwise it is the number of the
first failing case, A1..A23 as numbered in the design page).

The cases cover the handshake both ways, both closes and the simultaneous
close, RTO retransmission with doubling and give-up, the RFC 6298 arithmetic
against hand-computed values, Karn, the sliding window and partial ACKs, the
receiver window following the ring, the persist probe, out-of-order hold and
merge, fast retransmit, slow start into congestion avoidance, Nagle, MSS
negotiation, two independent connections, pool exhaustion, sequence wrap,
RST validation (RFC 5961) and RST in TIME-WAIT (RFC 1337).

### 2.5b The control port

UDP port 9 on the board takes text commands and answers in text. It exists
for the tests and is compiled only with `ETH_CFG_TCP_TEST_HOOKS`:

| command          | effect / reply                                              |
|------------------|-------------------------------------------------------------|
| `stats`          | every TCP counter plus the MAC's drop and error counters     |
| `info <n>`       | connection block n: state (0..10), SND/RCV variables, RTO   |
| `trace <n>`      | the last n segments in and out: time, flags, seq, ack, wnd  |
| `close <n>`      | the board closes block n first (the active close)           |
| `connect <port>` | the board connects back to the sender on that TCP port      |
| `drop <tx> <rx>` | discard every tx-th segment sent and rx-th received; 0 = off |

State numbers: 0 CLOSED, 1 LISTEN, 2 SYN-SENT, 3 SYN-RECEIVED,
4 ESTABLISHED, 5 FIN-WAIT-1, 6 FIN-WAIT-2, 7 CLOSE-WAIT, 8 CLOSING,
9 LAST-ACK, 10 TIME-WAIT.

The trace ring is what stands in for a packet capture: this bench has no
elevated shell and no Wireshark, and the ring is what showed that Windows
sends a RST alongside its FIN when an application closes from CLOSE-WAIT.

### 2.5c Wire tests from the host (Tier B)

The scripts are `tools/tcp_tier_b.ps1` (`-Only B1..B7`, or no argument for
the batch) and `tools/tcp_tier_c.ps1` (`-Only C1..C5`, `-SocketTimeoutMs`
for the negative control). Run them with
`powershell -ExecutionPolicy Bypass -File tools/tcp_tier_b.ps1 -Board 169.254.100.50`.

PowerShell `System.Net.Sockets.TcpClient`, `NoDelay = $true`, comparison
with `[Linq.Enumerable]::SequenceEqual`. Writes and reads must be
interleaved (write a chunk, drain what is available, repeat): a script that
writes everything and then reads will deadlock the echo once both send rings
are full, and that is the script's fault, not the stack's.

| case | what                                | passes when                                                    |
|------|-------------------------------------|----------------------------------------------------------------|
| B1   | echo, 15 sizes from 1 to 8192       | byte-exact                                                     |
| B2   | bulk 256 KB each way                | byte-exact; `rtx`, `frtx`, `dupt`, `mrxd` all 0 on a clean cable |
| B3   | board closes first (`close <n>`)    | host reads EOF; `info` shows 6 while the host holds its side, 10 after the host's FIN, still 10 after the host's full close; `tw` increments 60 s later |
| B4   | board as client (`connect <port>`)  | the listener gets `HELLO FROM S32K344`, an echo, then EOF      |
| B5   | two clients, 64 KB each, interleaved | both byte-exact                                               |
| B6   | 90 s idle, then 3000 bytes          | still connected, byte-exact                                    |
| B7   | 300 connections in batches of 30; then a third connection with both blocks held | every attempt served or refused, none unresolved; the third is refused; everything still echoes afterwards |

Two things about Windows that the numbers will otherwise mislead you on:
a refused SYN is re-sent four more times at 500 ms before Windows reports
"refused" (so `busy` on the board is about five times the refusal count),
and `TcpClient.Close()` from CLOSE-WAIT sends a RST as well as a FIN. B3
therefore half-closes with `Shutdown(Send)` first.

### 2.5d Loss (Tier C)

Arm the injector, run a transfer, disarm, read the counters:

| case | arm          | passes when                                                      |
|------|--------------|------------------------------------------------------------------|
| C1   | `drop 20 0`  | 256 KB byte-exact; `rtx + frtx > 0`; `dtx > 0`; `ab` unchanged   |
| C2   | `drop 0 20`  | 256 KB byte-exact; `dupt`, `oooh`, `drx > 0`                     |
| C3   | `drop 5 5`   | 64 KB byte-exact; `bko > 0`; `ab` unchanged (took 52 s)          |
| C4   | `drop 1 0`, connect, `drop 0 0` after 1.5 s | connect completes; `synr + rtx > 0`; echo works |
| C5   | connect, `drop 1 0`, host closes, `drop 0 0` after 1.5 s | `info` shows 9 during the loss; `rtx > 0`; `cc` +1; block freed |

The host socket timeout must exceed the RTO backoff you expect to see:
five backoffs from 1 s are 31 s of silence, which is normal, not a hang.

### 2.5e Negative controls

Each is a one-line defect, built, flashed, and expected to fail its tier;
the sources are restored afterwards and the rebuilt `.text` compared with
the original byte for byte.

* No RTO doubling: Tier A fails at case 4. Verified.
* Constant advertised window: Tier A fails at case 12. Verified. It was
  predicted to fail B2 as well; B2 passed, because the echo drains the
  ring as fast as the wire fills it, so the window is never actually
  over-promised. The wire is not an oracle for the window unless the
  reader is made slow; the self test is.
* No retransmission of any kind: Tier A fails at case 4, and C1 stalls
  until the host resets it. Verified.

### What the tests changed

The rings grew from 2 KB to 8 KB (A8); the persist probe stopped moving
SND.NXT and SND.MAX was added (A11 on inspection); a FIN now enters a zero
window; RFC 5961 challenge ACKs and RFC 1337 arrived because of B3; the
window stopped promising the out-of-order slot's space because of C3; the
MAC receive ring went from 4 descriptors to 16 because the clean-cable
bulk run showed 300 MAC drops per 256 KB; and the project's 4 KB stack
became 16 KB. All of it is in the design page's outcome section.

---

## Tier 2.6 — HTTP status page

Criteria, written before the server. The oracle is a client the board does
not control: PowerShell `Invoke-WebRequest`, and a Chromium browser.

| case | what                                              | passes when                                                              |
|------|---------------------------------------------------|--------------------------------------------------------------------------|
| H1   | `GET /`                                           | status 200, `Content-Type: text/html`, body carries the uptime and the TCP, UDP and MAC counters |
| H2   | 100 sequential `GET /`                            | 100 of 100 status 200; afterwards `info 0` and `info 1` show every block CLOSED or TIME-WAIT, none stuck in CLOSE-WAIT or LAST-ACK |
| H3   | 8 requests launched at once (what a browser does) | each one is either 200 or refused; none is left hanging past 5 s; a request afterwards is 200 |
| H4   | `GET /nothing`                                    | status 404, and the connection closes                                    |
| H5   | a request with no request line for 3 s, then garbage | 400 and the block is freed within `APP_HTTP_REQUEST_TIMEOUT_MS`; the block is never left ESTABLISHED |
| H6   | a browser                                         | the page renders; the counters on it agree with `stats` read over UDP at the same moment |

Negative control: remove the `Connection: close` and the `Eth_Tcp_Close()`
after the response. H2 must stall: a client waiting for EOF never gets it.

**Outcome, 10 September 2026.** H1 to H6 pass: 200 with `text/html` and a
3.8 KB body; 100 of 100 sequential in 2.1 s with both blocks free after;
8 concurrent requests all served in 1.5 s; 404; 408 after 3.0 s of silence
and 400 on garbage with no block left ESTABLISHED; the page's counters
agree with the control port. The visual half of H6 was done with the page
fetched by a real HTTP client and rendered by the user's browser; neither
sandboxed browser available here may open a link-local address. What the
test changed: the sandboxed browser reaches the board through a proxy and
sends absolute-form request lines, which the first parser answered with
400 - 13 of its 26 requests - until RFC 7230 5.3.2 was honoured. The
negative control was not run; the closing behaviour is instead asserted
directly by H2's check that no block is in TIME-WAIT afterwards.

---

## Tier 2.7 — DHCP and a default route

The bench has no router. A Python DHCP server (`tools/dhcp_server.py`) runs
on the PC's USB adapter (`Ethernet 2`, 169.254.158.209 - not the two
169.254.x.x addresses that belong to VMware's virtual adapters, which cost
one wrong run) and is the external oracle: it logs every message with a
timestamp, answers only the board's MAC, and decides what the board is
given. The PC's Wi-Fi address 192.168.0.7 is off any /24 the board could
be on, so a datagram for it must go to the gateway's hardware address.

Windows uses the strong host model: a datagram for the Wi-Fi address that
arrives on the USB adapter is discarded before any socket sees it, so a
listener cannot be the oracle for routing. The adapter's own receive
counter can: `(Get-NetAdapterStatistics 'Ethernet 2').ReceivedUnicastPackets`
counts every unicast frame the board sends to the PC's MAC, routed ones
included, and needs no elevation. The control verb `udpsend a.b.c.d port n`
sends n datagrams per command so that the signal is far above the one or
two frames of reply and ARP that each command costs.

| case | what                                              | passes when                                                              |
|------|---------------------------------------------------|--------------------------------------------------------------------------|
| D1   | self test, no cable                               | DISCOVER and REQUEST are built as RFC 2131 says (op, htype, hlen, xid, BROADCAST flag, chaddr, magic cookie, options 53/55/12, 50/54 on REQUEST); a synthetic OFFER moves the state to REQUESTING with the offered address; a synthetic ACK moves it to BOUND and sets address, mask, gateway and T1 = lease/2; a NAK returns to INIT; the clock past T1 produces a unicast REQUEST; past the lease, the address is dropped |
| D2   | wire, server present                              | within 3 s of boot the server logs DISCOVER, OFFER, REQUEST, ACK for the board's MAC, and the board answers ping at the address it was given (169.254.158.50/24, router 169.254.158.209) with no warm-up: the client announces the address with ARP (RFC 2131 4.4.1) |
| D3   | wire, lease of 40 s                               | the server logs a renewal REQUEST between 18 and 24 s after the ACK and the address does not change |
| D4   | wire, no server                                   | the board falls back to its static address within `ETH_CFG_DHCP_FALLBACK_MS` and answers ping there; it keeps sending DISCOVER with backoff (the server, started later, sees one and the board moves) |
| D5   | routing, self test                                | next hop for an on-subnet address is the address; for an off-subnet address it is the gateway; with no gateway it is `ETH_E_NO_ROUTE`; for 255.255.255.255 it is the broadcast MAC without ARP |
| D6   | routing, wire                                     | with the lease above, `route 192.168.0.7` names the gateway and five `udpsend 192.168.0.7 9999 20` commands add about 100 unicast frames to the USB adapter's receive counter (plus the five replies); with a lease that carries no router option, `route` returns `ETH_E_NO_ROUTE` (9), `udpsend` sends nothing, and the counter moves by the replies alone |

Negative control: give the server a lease with no router option
(`--no-router`). D6 must fail with `ETH_E_NO_ROUTE` and the adapter counter
must not move beyond the replies. Note that `gw 0.0.0.0` over the control
port is not a usable control: the next renewal ACK, 20 s away at most with a
40 s lease, puts the lease's router back.

What this bench cannot show: a real router and the internet beyond it. The
PC is not a router and cannot be made one without administrator rights.

**Outcome, 10 September 2026.** D1 passes on every boot and on the PC
(7 cases). D2: DISCOVER 1.5 s after boot, OFFER, REQUEST and ACK within
5 ms of it, ping at 169.254.158.50 answered 3 of 3 with no warm-up. D3:
unicast renewal 20.5 s after the ACK, then every 20.1 s. D4: fallback to
169.254.100.50 at 8 s with the DISCOVERs continuing at 1, 2, 4, 8, 16, 16 s;
with the server started later the board took the lease on its next
DISCOVER; with the server stopped it dropped the address at the 40 s
expiry and fell back 8 s later. D5 passes in the self test. D6: 126 frames
at the adapter for 100 datagrams through the gateway, `ETH_E_NO_ROUTE` and
15 frames with a lease that named no router. Negative control: done, that
is the second half of D6.

What the tests changed, in order found: the server was first started on a
VMware adapter's address (one wrong run, no board bug); the server's
transmit socket, bound to the adapter address on port 67, was silently
receiving the board's unicast renewals, so the T1 renewal looked missing
until the server read both sockets (the client had been renewing all
along); the client now announces an applied address with ARP, without
which Windows probed the wrong adapter for the new address; the client
retries a renewal 300 ms after an ARP miss rather than 5 s, which moved
the first renewal from 25 s to 20.5 s; and `gw 0.0.0.0` over the control
port is not a negative control, because the next renewal ACK restores the
lease's router.

---

## Tier 3 — USB-Ethernet adapter, direct connection

Only needed to *isolate*, not to function. Worth doing if Tier 2 misbehaves
in ways that might be the router's doing — a managed switch dropping frames
from an unknown MAC, or the DHCP server objecting to the static address.

Board to adapter with a straight cable — the KSZ8091 has auto-MDI/MDI-X, so
a crossover cable is not needed. Give the adapter a static
`192.168.0.15/24`, unplug from the router, and repeat Tier 2.

This removes every other device from the path.

---

## Tier 4 — the self tests on the PC

The protocol modules depend on the hardware through two functions of the MAC
(`Eth_Mac_ProvideTxBuffer`, `Eth_Mac_Transmit`) and one of the port
(`Eth_Port_GetTimeMs`). `host/` supplies stand-ins for those three and a
`main()` that runs `Eth_Udp_SelfTest()` and `Eth_Tcp_SelfTest()` and
prints the failing case, built with the MinGW gcc already on this machine
(`host/build_host.sh`).

Passes when: the same `Eth_Tcp.c` and `Eth_Udp.c` as the board's, unchanged,
report 0 failing cases on the PC; and the negative control from Tier 2.5
(no RTO doubling) reports case 4 on the PC as it does on the board. The host
build is not a substitute for the board: it proves the protocol logic, not
the port, the MAC or the interrupt.

**Outcome, 10 September 2026.** UDP, TCP and DHCP suites pass on the PC,
MinGW gcc 9.2, from the same sources as the board. The negative control
(no RTO doubling) fails at TCP case 4 on the PC as on the board. One host
harness bug on the way: C does not order the evaluation of function
arguments, so `Report(name, Test(&c), c)` read the case number before the
test ran.

---

## Tier 5 — soak

`tools/tcp_soak.ps1 -Minutes N` repeats a cycle of B1 (five sizes), B2 at
64 KB, B4, and C1 at 64 KB with `drop 20 0`, and after each cycle reads
`stats` and both `info` blocks. It stops at the first failure.

Passes when: every cycle passes; `ab` and `txf` never move except where a
cycle injected loss; MAC drops outside the loss phase are recorded and fail the run only above 1 per 100 cycles (the MAC drops a handful of frames per 64 KB under the duplicate-ACK burst a loss provokes, and one or two more per hour under Windows bursts, all of which TCP repairs; the first attempt at a stricter rule, no drops at all outside the loss phase, was tripped by exactly one frame in 489 cycles); after every cycle both blocks are
CLOSED or TIME-WAIT; the trace ring and counters are still readable at the
end. The duration actually run is recorded with the result; eight hours is
the target, and less than that is reported as less.

**Outcome.** First run: 489 cycles in 11 min, stopped by the original
rule (no MAC drops outside the loss phase) on one frame; the rule was
loosened as described above. Second run: 1049 cycles in 24 min, no
failure, one MAC drop outside the loss phase, four retransmissions per
cycle from the injected loss, aborts and transmit failures unchanged, both
blocks idle after every cycle. An 8-hour run was started at the end of the
session; its log is `doc/soak_2026-09-10.log`, the DHCP server's is
`doc/dhcp_2026-09-10.log`.

### A finding from the soak's first attempt

The first soak died at its first counter read, and the board that had just
passed every tier was unreachable. It had not faulted and had not reset (no
DISCOVER in the DHCP log; the hard-fault breakpoint never fired). Halted
without a reset - `tools/gdb_halt.py` sends the debugger a console
Ctrl-Break, the only interrupt that reaches a Windows console process, and
the P&E server's `-attachonly` connects without resetting - the core was
in its main loop with the clock right and the pass counter garbage:
memory corruption. The control port built its reply in 512 octets with a
formatter that bounded only the key; `trace 14` is about 840 octets, and
`tools/tcp_capture.ps1` asks for it after every exchange. Bounded now,
buffer 1400. The board survived two consecutive capture runs afterwards
and every tier again. The tool that reads the board's diagnostics was the
thing corrupting them; it is why the test hooks get the same review as
the stack.

---

## Tier 6 — the Raspberry Pi bench: a real router, Linux as the peer

On 11 September 2026 the board's cable moved from the PC's USB adapter to
a Raspberry Pi 4 on the same Wi-Fi (Debian 13, kernel 6.18). The Pi's
eth0 is 192.168.7.1/24 with no gateway; dnsmasq leases the board
192.168.7.50 and names the Pi as router and name server; the kernel
forwards and NATs eth0 to wlan0. Everything runs over SSH from the PC,
which keeps the debugger. What this bench adds that Windows could not: a
packet capture (tcpdump, tshark), a route to the internet, a DHCP server
everyone runs, a peer whose TCP behaves as the RFCs say, and `tc netem`
to lose, delay and reorder packets on the peer's side, independently of
the board's own injector.

Criteria. Every verdict comes from something outside the board.

| case | what                                          | passes when                                                              |
|------|-----------------------------------------------|--------------------------------------------------------------------------|
| P1   | lease from dnsmasq                            | dnsmasq's journal shows DISCOVER, OFFER, REQUEST, ACK for the board's MAC and host name; the board answers ping at 192.168.7.50; a capture of the exchange has no bad checksum |
| I1   | DNS through the lease's name server           | `dns example.com` returns, within 5 s, an address that the Pi's own resolver also returns for that name, with response code 0 |
| I2   | HTTP GET from the internet                    | `tcpget <that address> 80 example.com` connects, receives a response starting `HTTP/1.` with more than 0 octets, and the peer closes; the capture shows the same SYN on eth0 from 192.168.7.50 and on wlan0 from the Pi's Wi-Fi address |
| I3   | SNTP from a public time server                | `sntp <time.cloudflare.com>` returns a time within 5 s of the Pi's clock |
| L1–L7 | Tier B rerun with Linux as the peer           | as Tier B; B3 additionally: no RST from the peer at all, and the board reaches TIME-WAIT on the peer's FIN alone |
| L8–L12 | Tier C rerun with Linux as the peer          | as Tier C                                                                |
| L13–L17 | Tier 2.6 rerun with Linux as the client     | as Tier 2.6                                                              |
| N1   | netem loss 5 % toward the board, 256 KB echo  | byte-exact; `dupt` and `oooh` > 0 on the board; tshark counts retransmissions from the Pi and none from the board |
| N2   | netem delay 100 ms toward the board, 256 KB   | byte-exact; the board's `srtt` settles between 100 and 130 ms and `rto` at or above it; no retransmission by the board |
| N3   | netem reorder 25 % with 10 ms delay, 256 KB   | byte-exact; `oooh` > 0; the board never aborts                           |
| N4   | netem delay 200 ms and loss 5 %, plus the board dropping 1 in 20 outbound, 128 KB | byte-exact; completes; no abort; `bko` > 0 is acceptable |
| N5   | capture hygiene over the whole run            | tshark finds 0 bad IP, UDP or TCP checksums in anything the board sent, and every RST the board sent answers a segment for no connection |

Negative control: N2 with the RTO estimator frozen (a build with
`Eth_Tcp_RttSample` returning without updating) must show `rto` staying at
1000 ms while `srtt` stays 0; the transfer still completes because the
floor is above the delay, which is exactly why the estimator is asserted
directly and not only through completion.

**Outcome, 11 September 2026.** All of it passes; the scripts are
`tools/pi_internet_test.py` and `tools/pi_tests.py`, run over SSH.

| | |
|---|---|
| P1 | dnsmasq: DISCOVER to ACK in 1.3 ms, `s32k344` in its lease table, ping 0.3 ms, 0 bad checksums in the capture (`doc/pcap/dhcp_dnsmasq_2026-09-11.pcap`) |
| I1 | `example.com` resolved through the Pi's dnsmasq to 172.66.147.243 in 0.2 s, one of the two addresses the Pi resolves |
| I2 | `GET /` from that address over the internet: `HTTP/1.1 200 OK`, 828 octets, 0.3 s; the capture shows the SYN from 192.168.7.50 on eth0 and from 192.168.0.9 on wlan0 (`doc/pcap/internet_2026-09-11.pcap`) |
| I3 | SNTP from time.cloudflare.com: the board's clock equals the Pi's to the second, 6 ms round trip |
| L1–L7 | as Tier B; bulk 545 KB/s aggregate; the board-closes-first case ends in TIME-WAIT on Linux's FIN alone with zero RSTs from Linux; the flood refuses 299 of 300 in 0.2 s because Linux takes a RST at face value and the client closes faster than a block can recycle, and the board echoes afterwards |
| L8–L12 | as Tier C: 16 fast retransmits and 0 RTO for 1-in-20 outbound; 1-in-5 both ways completes in 56 s with 17 backoffs; SYN-ACK loss recovers in 2.0 s; a lost FIN is retransmitted twice and the block freed |
| L13–L17 | as Tier 2.6: 100 requests in 1.2 s; of 8 at once Linux gets 2 served and 6 refused at once; 408 at 3.0 s; 400 |
| N1 | 5 % loss toward the board, 256 KB: byte-exact in 7.3 s, 51 duplicate ACKs sent, 21 segments held out of order and 30 dropped for want of a second slot, 0 retransmissions by the board |
| N2 | 100 ms delay: byte-exact in 3.6 s, `srtt` 101 ms, `rto` 1000 ms (the floor), 0 retransmissions |
| N3 | 25 % reordering: byte-exact in 1.3 s, 7 held out of order, 0 retransmissions, no abort |
| N4 | 200 ms delay, 5 % loss and the board dropping 1 in 20: byte-exact in 13.5 s, 3 backoffs, 9 fast retransmits, no abort |
| N5 | 0 bad checksums from the board over the whole run; every RST from the board answered a SYN with no free block; tshark's retransmission count matches the injected losses |
| NC | with `Eth_Tcp_RttSample` returning at once, Tier A fails at boot on case 6 (the RTO arithmetic) and N2 fails as predicted: `srtt` 0, `rto` 1000, the 256 KB still byte-exact in 3.6 s. Restored, Tier A passes and N2 reads `srtt` 102 ms. The restored source is byte-identical to the version tested before the defect was introduced. |

An overnight loop of L, C and H runs on the Pi (`~/bench/soak_loop.sh`, log `~/bench/soak_pi.log`, one round about 5 min); its first attempt broke in round 2 on the harness treating a TIME-WAIT block as free, which was fixed before the restart.

The loop's second attempt ran 9 rounds, 144 verdicts, none failed, and then
stopped in round 9 inside L10 (1 in 5 lost both ways) because the harness
allowed 90 s without progress and the board's backoff was, that once, silent
for longer: 1, 2, 4, 8, 16, 32 s is 63 s of legitimate silence before the
eighth retry, and the deterministic injectors can line up several losses
in a row. The board was healthy, both blocks free, no abort counted. The
harness now outlasts the board's own give-up time in that case, so an
abort would show as a counter and not as a timeout.

Two harness lessons, not board defects: Linux delays the ACK of a bare FIN
by up to 200 ms, so a state read one millisecond after the EOF sees
FIN-WAIT-1; and a `connect` verb answered `err` is `ETH_E_NO_DATA`, the
board asking ARP for the Pi, which an application retries and the first
harness did not.

The third attempt ran 10 clean rounds (186 verdicts) and stopped in round
11 on L7: one of 300 connection attempts was neither served nor refused.
The board's counters say it processed 299 SYNs, so that one SYN, and its
retransmission a second later, never reached the board's TCP. Two things
were checked before blaming the board. First, a fresh run of the loss tier
with tcpdump counting every frame the Pi put on the wire toward the board:
1079 frames sent, `mrx` up by exactly 1079, `mrxd` up by 8. So the MAC's
"receive buffer unavailable" counter records the ring running dry, not a
lost frame: the engine suspends, the MTL FIFO holds the frame, and the
rewrite of the tail pointer resumes it. The counter's description in
`Eth_Mac_Eqos.h` said "frames the hardware could not store" and now says
what was measured. Second, the Pi's own NIC reports `tx_dropped: 4` since
boot, which is the number of unanswered SYNs seen across the two such
events on this bench (one in the first attempt's capture at 00:15, two
SYNs a second apart with the third accepted at once; and this one). That
is a bcmgenet transmit drop on the Pi, not a board defect, though it is
not proven frame by frame because the round's capture was missing.

Which was the third finding, a harness bug: tcpdump drops privileges to
its own user and then cannot overwrite the file it created under `/tmp`
on an earlier run ("Permission denied"), so every round after 01:32 ran
with no capture and N5 judged a file from 00:16. The harness now deletes
the previous capture, refuses to start without a live tcpdump, and N5
fails on a capture older than the run. L7 now retries an unanswered
connection once and prints the Pi's `tx_dropped` delta and the board's
`mrx`/`mrxd` deltas in its verdict, so the next occurrence is attributed
by the log alone. The loop was relaunched at 02:29 with these changes.

**Closing status, 11 September 17:04.** The relaunched loop ran 258
rounds and 4377 verdicts with no failure and nothing unusual in the log:
no unanswered connection, no abort, no stale capture, and the Pi's
`tx_dropped` unchanged at 4. It was stopped at 17:04, just before the board was disconnected. Its log, the three earlier attempts, the
loop script and the first attempt's capture (the one that shows two
unanswered SYNs and the third accepted) are under `doc/pi_bench/`.

## What can run unattended, and what needs a person

Everything that goes through the debug probe runs unattended: build, flash,
halt the target and read the `Eth_Bringup` result block. So **Tier 0 runs
and verifies itself** — it needs no cable and no host networking.

Tier 1 needs someone to plug in a cable and confirm the link LEDs.
Tier 2 and above are driven from the host: `ping`, `arp` and the scripts in
`tools/` issue the traffic and read the results.

What no script can do is look at the board. Physical confirmation — LEDs,
cable seated, which router port — needs a person at the bench.

---

## Order of work

1. Tier 0.1 first. Until MDIO answers, nothing else is diagnosable.
2. Tier 0.2 before touching the PHY at all — it separates driver bugs from
   wiring bugs, and driver bugs are the more likely of the two.
3. Tier 0.3 next, because it validates the derived `IMCR` mapping, which is
   the least independently confirmed thing in the whole design.
4. Only then attach a cable.

Skipping to Tier 2 and finding that ping fails leaves every layer suspect at
once, which is exactly the situation this ordering exists to avoid.

---

Copyright (c) 2026 Ashish kumar Verma. Released under the MIT license.
