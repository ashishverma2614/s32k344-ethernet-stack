# S32K344 Ethernet Stack

**Bare-metal Ethernet and TCP/IP for the S32K344 microcontroller and the
FRDM-A-S32K344 board, written from scratch in C.**

[![Build](https://github.com/ashishverma2614/s32k344-ethernet-stack/actions/workflows/build.yml/badge.svg)](https://github.com/ashishverma2614/s32k344-ethernet-stack/actions/workflows/build.yml)
[![Release](https://img.shields.io/github/v/release/ashishverma2614/s32k344-ethernet-stack?sort=semver)](https://github.com/ashishverma2614/s32k344-ethernet-stack/releases/latest)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

![S32K344 Ethernet Stack: Ethernet frame, protocols, MIT license](doc/img/social-preview.png)

**[Download firmware](https://github.com/ashishverma2614/s32k344-ethernet-stack/releases/latest)** ·
**[Test plan and results](doc/TEST_PLAN.md)** ·
**[Beginner's course](doc/networking-from-the-wire-up.md)** ·
**[TCP design](doc/tcp-design.md)** ·
**[Changelog](CHANGELOG.md)**

Drivers for the Ethernet MAC (Synopsys DWC_EQOS, the S32K344's EMAC, also
called GMAC) and the KSZ8091 PHY over RMII; interrupt-driven receive; ARP,
IPv4, ICMP, UDP, a DHCP client and a full RFC 9293 TCP; an HTTP status page;
DNS, HTTP and SNTP clients. No RTOS, no heap and no vendor SDK: no RTD
drivers, no lwIP, no generated code and no configuration tool. The whole
firmware fits in about 45 KB of flash.

![The FRDM-A-S32K344 board](doc/img/frdm-a-s32k344-board.jpg)

*The FRDM-A-S32K344 this stack runs on: the S32K344 in the middle, the
Ethernet socket (J7) and its magnetics on the right, the USB-C debug
port on the left.*

Copyright (c) 2026 Ashish kumar Verma. Released under the MIT license; see
[LICENSE](LICENSE).

**Receive is interrupt-driven.** The ring is never polled - the core sleeps
between frames and is woken by the EMAC receive vector. See section 6, which
also explains how that claim was made falsifiable rather than merely
asserted.

**There is a TCP.** RFC 9293 with RFC 6298 retransmission timing and
RFC 5681 congestion control, all eleven states, owned buffers, and - the part
a clean cable can never show - retransmission proven against real Windows and
Linux peers with the board discarding one segment in twenty, and one in five,
on command. See section 8 and `doc/tcp-design.md`.

**It asks the network for its address and serves a page about itself.** A
DHCP client (section 9) obtains address, mask and router and keeps the lease
renewed; an HTTP status page (section 10) shows every counter the stack keeps,
served by the TCP under test. The protocol self tests also build and run on
a PC (section 11), and soak scripts run the wire tests for hours (sections 12
and 13).

---

## Contents

- [Status](#status)
- [Ownership: what this repository contains](#ownership-what-this-repository-contains)
- [Hardware and tools](#hardware-and-tools)
- [Quick start](#quick-start)
- [1. Layout](#1-layout)
- [2. Building](#2-building)
- [3. Configuration](#3-configuration)
- [4. Self tests](#4-self-tests)
- [5. Documentation](#5-documentation)
- [6. Interrupt-driven receive](#6-interrupt-driven-receive)
- [7. UDP](#7-udp)
- [8. TCP](#8-tcp)
- [9. DHCP and the default route](#9-dhcp-and-the-default-route)
- [10. The HTTP status page](#10-the-http-status-page)
- [11. The protocol tests on the PC](#11-the-protocol-tests-on-the-pc)
- [12. Soak, and the tools](#12-soak-and-the-tools)
- [13. The Raspberry Pi bench: a real router, the internet, Linux as the peer](#13-the-raspberry-pi-bench-a-real-router-the-internet-linux-as-the-peer)
- [14. Values that must not drift](#14-values-that-must-not-drift)
- [15. Limits](#15-limits)
- [16. Known issues](#16-known-issues)
- [17. License](#17-license)
- [18. Trademarks and names](#18-trademarks-and-names)

---

## Status

| | |
|---|---|
| Builds | terminal and S32 Design Studio, 0 warnings with `-Wall -Wextra -Wconversion -Wshadow`; cppcheck clean; Doxygen clean |
| Self tests on every boot | 43 cases: UDP 13, TCP 23, DHCP and routing 7 |
| All test cases | 112, all passing: the 43 above plus 69 on the board and on the wire against Windows and Linux peers; 6 negative controls fail exactly where predicted |
| Soak | 7,932 cycles against Windows and 280 rounds against Linux, no stack defect found |
| Known issues | three, described in section 16; read it before leaving a board on a network unattended |

The test plan, every criterion and every measured result are in
`doc/TEST_PLAN.md`.

---

## Ownership: what this repository contains

Every source file here was written for this project: the stack in `eth/`,
the application in `src/`, the start-up code, boot header and linker script
in `Project_Settings/`, the register map in `include/`, the PC test harness
in `host/` and the scripts in `tools/`.

No vendor source file is included or needed. There is no SDK startup code,
no vendor linker script, no vendor device header, no CMSIS and no vendor
driver. The image the hardware tests ran on was rebuilt from this
repository and compared byte for byte with the original. It is identical.

What does come from the chip and board makers is hardware facts: register
addresses and bit positions, pin assignments, the memory map and the boot
header format. They come from the S32K3xx reference manual, the S32K344 data
sheet, the KSZ8091 data sheet, the board schematic and the S32K344 register
description (SVD), and the comments cite them where they are used. The
compiler and its C library (newlib) are linked from the toolchain, not
copied into this repository.

The files `.project`, `.cproject`, `.settings/` and
`Project_Settings/Debugger/` are S32 Design Studio project configuration,
so that the project opens in the IDE.

---

## Hardware and tools

| | |
|---|---|
| Board | FRDM-A-S32K344: S32K344 (Cortex-M7, lockstep), KSZ8091RNA PHY over RMII with a 50 MHz reference oscillator, RJ45 socket J7 |
| Debug probe | the board's on-board OpenSDA (USB-C) or a P&E Multilink on J9 |
| IDE (optional) | S32 Design Studio 3.6, free from the manufacturer; it brings the GNU Arm compiler 11.4 and the P&E GDB server |
| Compiler only | any `arm-none-eabi-gcc` 11 or later; point `GCC_DIR` at it |
| PC tests (optional) | MinGW or any host gcc for `host/`; PowerShell 5 and Python 3 for `tools/` |

---

## Quick start

1. **Get the code.** Clone this repository.
2. **Build and flash.** Either:
   - **In S32 Design Studio:** `File > Import > General > Existing Projects
     into Workspace`, select the cloned folder, finish, then build
     `Debug_FLASH` and start the `Ethernet_FRDM_S32k344_Learning_Debug_FLASH_PNE` launch configuration; or
   - **From a terminal:** `./build.sh`, then `./build.sh flash`. Use
     `PE_INTERFACE=OPENSDA ./build.sh flash` for the on-board debugger.
3. **Connect.** Plug J7 into a router or switch with a DHCP server. The board
   asks for an address under the host name `s32k344`. With no DHCP server it
   falls back to 169.254.100.50/16 after 8 seconds.
4. **Check it.** Ping the address, open `http://<address>/` for the status
   page, or send anything to UDP or TCP port 7 and get it echoed back.

The board's MAC address is `02:00:00:00:00:01`, a locally administered
address. Change `ETH_CFG_MAC_ADDR_*` in `eth/cfg/Eth_Cfg.h` before putting two
boards on one network.

---

## 1. Layout

```
eth/
  inc/       Eth_Types.h  Eth_Port.h  Eth_If.h   the three contracts
  cfg/       Eth_Cfg.h                           the only file you edit
  board/     Eth_Board.h  Eth_Pinmux.h           board wiring, pin mux
  mac_eqos/  Eth_Mac_Eqos.{h,c}                  Synopsys DWC_EQOS driver
  phy/       Eth_Phy.h  Eth_Phy_Ksz8091.{c,h}    PHY behind a vtable
  net/       Eth_Net / Arp / Ipv4 / Icmp /       protocol layer
             Udp / Dhcp / Tcp
  port/s32k344/ Eth_Port_S32K344.c               the ONLY device-specific file
  Eth_If.c                                       facade
src/         main.c, App_Http.c, App_Client.c    application
include/     S32K344_Regs.h                      the registers this project uses
Project_Settings/
  Startup_Code/  startup.S  boot_header.c        reset, vector table, boot header
  Linker_Files/  S32K344_flash.ld                memory map
  Debugger/      *.launch                        S32DS debug configurations
host/                                            the protocol self tests built for the PC
tools/                                           test scripts for the PC and a Raspberry Pi
doc/                                             the records: TEST_PLAN.md, tcp-design.html,
                                                 networking-from-the-wire-up.html, soak and
                                                 DHCP logs, pcap/, pi_bench/
documentation/                                   Doxygen config and generator
build.sh, analyse.sh                             terminal build, static analysis
```

### Why it is split this way

The S32K344's EMAC is a licensed **Synopsys DWC_EQOS**, the same IP found in
i.MX RT, STM32MP1 and Renesas RZ/N. Its registers, descriptor format and DMA
semantics are identical across all of them. So the descriptor rings, the DMA
handling and MDIO framing - the hard, bug-prone parts - live *above* the
porting seam and move to another EQOS device unchanged.

What differs between those devices is clock gating, pin multiplexing, cache
maintenance and where the PHY reset line lands. That is exactly what
`Eth_Port.h` isolates, and it is eight functions.

Verified mechanically: **no file above `eth/port/` contains a single
S32K-specific reference.** `Eth_Mac_Eqos.c` includes only `Eth_Mac_Eqos.h`,
`Eth_Port.h` and `Eth_Cfg.h`; it defines its own EQOS register offsets and
reaches them through `Eth_Port_GetMacBase()`.

**To port to another EQOS device:** write one file implementing `Eth_Port.h`.
**To port to another PHY:** write one file exporting an `Eth_PhyDriverType`.
**To port to a non-EQOS MAC:** replace `eth/mac_eqos/`; everything else stands.

---

## 2. Building

### In S32 Design Studio

Import the folder as described in the quick start, then build `Debug_FLASH`
or `Release_FLASH`. The `.cproject` carries every stack directory on the
include path, links `Project_Settings/Linker_Files/S32K344_flash.ld`, and
passes `-nostartfiles` with the newlib "no I/O" library selection, the same
link the terminal build uses.

`Debug_FLASH` compiles at the IDE's default debug optimisation, so its image
is larger than the terminal build's and not byte-identical to it. Both use
the same sources, start-up code and linker script.

### From a terminal

```sh
./build.sh          # build into build/
./build.sh clean    # remove build/
./build.sh flash    # build, then program over the P&E probe
./build.sh -v       # show every command line
```

`build.sh` uses the compiler inside S32DS by default and needs nothing else
from the IDE. Three things it does that are worth knowing:

- **`-nostartfiles`.** `startup.S` is the whole start-up path: vector table,
  SRAM ECC initialisation, `.data` copy, `.bss` clear, VTOR, FPU enable,
  then `main`.
- **A fixed link order.** The order of the object files decides where each
  function lands in flash. It matches the build the hardware tests ran on,
  so a rebuild reproduces that image exactly.
- **Intel hex, not binary.** The boot header lives in data flash at
  0x10000000 and the program at 0x00400000; a raw binary would be about
  250 MB of padding.

```sh
./analyse.sh        # cppcheck over eth/, src/ and host/; exit 1 on any finding
```

Every file is compiled with `-Wall -Wextra -Wconversion -Wshadow` and is
clean. `analyse.sh` is cppcheck, **not** a MISRA compliance run - cppcheck's
MISRA addon needs the rule wording, which MISRA licenses and does not permit
redistributing, so it ships with neither the tool nor this project. The two
overlap in places; the other ~140 rules are simply unmeasured. Do not read a
clean run as a compliance claim.

---

## 3. Configuration

Everything tunable is in **`eth/cfg/Eth_Cfg.h`**, and nothing outside it
contains a policy decision. Ring lengths, buffer size, MAC and IP addresses,
feature switches for ARP, ICMP, UDP, DHCP and TCP, timeouts. Bad
combinations are caught at compile time by `ETH_STATIC_ASSERT`, not at
3 a.m. on the bench. Every switch is `#ifndef`-guarded, so a build can
override it: `EXTRA_CFLAGS="-DETH_CFG_ENABLE_DHCP=0" ./build.sh`.

Defaults: MAC `02:00:00:00:00:01` (locally administered), IP
`169.254.100.50/16`, no gateway. With `ETH_CFG_ENABLE_DHCP` (on by default)
those are the *fallback*: the board starts unconfigured, asks for a lease,
and applies the static values only if nothing answers within
`ETH_CFG_DHCP_FALLBACK_MS` (8 s), replacing them the moment a lease arrives.

The address is link-local on purpose. Windows gives a USB-Ethernet adapter an
automatic `169.254.x.x/16` address when no DHCP server answers, so a direct
cable works with **no host configuration at all**. For a router instead, set a
LAN address such as `192.168.0.50/24` - but do not put it on a subnet the host
already reaches over Wi-Fi, or the route becomes ambiguous.

---

## 4. Self tests

Six, and they are not equivalent:

| Function | What it proves | Cable? |
|---|---|---|
| `Eth_SelfTestLoopback()` | Descriptor rings, DMA, buffer ownership, cache | No |
| `Eth_SelfTestPhyLoopback()` | **All of the above, plus every RMII pin and the reference clock** | No |
| `Eth_SelfTestRxInterrupt()` | **Interrupt delivery** - the vector, the NVIC, and `RIE` | No |
| `Eth_Udp_SelfTest()` | **UDP receive validation** - malformed lengths, absent and wrong checksums, port 0 | No |
| `Eth_Tcp_SelfTest()` | **23 cases against a synthetic peer** - both opens, all closes, RTO with doubling and give-up, the RFC 6298 arithmetic, Karn, windows, persist, out-of-order, fast retransmit, slow start, Nagle, MSS, sequence wrap, RST validation - with emissions captured and the clock injectable | No |
| `Eth_Dhcp_SelfTest()` | **The DHCP client end to end** - message construction, a foreign OFFER ignored, OFFER to REQUEST to ACK, T1 and T2 renewals, lease expiry, the fallback, the backoff, a NAK - against synthetic replies with the clock injectable | No |

MAC loopback turns the frame around *inside* the MAC, upstream of the pads, so
it cannot see a pin or clock fault at all. PHY loopback turns it around at the
far end of the RMII bus, so the frame must cross `TXD0`, `TXD1`, `TX_EN`
outwards and `RXD0`, `RXD1`, `RX_DV` back.

Run all three, in that order. MAC passing while PHY fails means the driver is
sound and the fault is the pin mux or the clock. Both failing means the fault
is in the driver and the pins are not worth looking at yet.

The third is different in kind, and worth being precise about. The first two
poll `Eth_Mac_Receive()` until the descriptor comes back - which is right for
what they measure, and means **both of them pass perfectly well with the
vector unrouted and the interrupt controller masked.** Neither can tell you
anything about interrupt mode. `Eth_SelfTestRxInterrupt()` instead waits on
the event flag that only the interrupt handler sets, so `ETH_OK` from it is
direct evidence that interrupt 107 reached `ENET_2_Handler`. Its two failure
codes separate the causes: `ETH_E_TIMEOUT` is an interrupt-delivery fault and
does not implicate the datapath at all, `ETH_E_HARDWARE` is the reverse.

**A warning worth heeding.** During bring-up, PHY loopback failed for hours
and was used as evidence that the transmit pin mux was wrong. It was not - the
clock divider was wrong, so the whole RMII path was dead and the test could
not have passed under any mux setting. A self test whose own datapath is part
of what it measures cannot tell "the thing I am measuring is broken" from "I
am broken". What settled it was an instrument *outside* the board: the receive
byte counter of the USB-Ethernet adapter.

---

## 5. Documentation

Everything is in this repository; nothing lives anywhere else, and every
document below reads directly on GitHub.

Written documents, in `doc/`:

| file | what it is |
|---|---|
| [`TEST_PLAN.md`](doc/TEST_PLAN.md) | every test tier, its pass criteria written before the code, and the measured outcome |
| [`tcp-design.md`](doc/tcp-design.md) | the TCP design: state machine, timers, windows, and the verification criteria |
| [`networking-from-the-wire-up.md`](doc/networking-from-the-wire-up.md) | a twelve-chapter course on Ethernet and TCP/IP for beginners, built around this board and real captures from it |
| `*.html` | the same two documents as standalone pages, for reading offline in a browser |
| `*.log`, `pcap/`, `pi_bench/` | the raw records behind the numbers in this file |

The API reference is generated from the source comments with Doxygen:

```
documentation\generate_docs.bat     double-click, or run from a prompt
documentation/generate_docs.sh      same thing for Git Bash / CI
```

Both locate Doxygen themselves - it does not need to be on `PATH`, because
"add to PATH" is an optional checkbox in the Windows installer that is easy to
miss. Output lands in `documentation/html/index.html`.

If Doxygen is missing:

```
winget install --id DimitriVanHeesch.Doxygen
winget install --id Graphviz.Graphviz     # optional: call graphs
```

With Graphviz installed, set `HAVE_DOT = YES` in `documentation/Doxyfile`.

---

## 6. Interrupt-driven receive

`ETH_CFG_ENABLE_RX_INTERRUPT` defaults to **1**. The receive ring is not
polled: the DMA raises `RI` on the EMAC receive vector, the handler records
the event, and `Eth_MainFunction()` drains the ring only when an event is
outstanding. Between frames the core sleeps in `WFI`.

```c
for (;;)
{
    (void)Eth_MainFunction();   /* drains only if the handler said so */
    Eth_WaitForEvent();         /* sleeps until an interrupt arrives  */
}
```

### The drain is conditional, and that is the point

It would have been easy to leave the unconditional drain in place as a safety
net. That would have been a serious mistake — not because it would misbehave,
but because it would have destroyed the evidence. With a polled drain still
running, the interface keeps working with the vector unrouted, the controller
masked, or `RIE` never set, and every test meant to prove interrupt mode
passes without a single interrupt being taken.

Because the drain is conditional, **there is no other path by which a frame
can leave the ring**, so a working ping is by itself proof that the vector
fired. This was verified by building a variant with the `NVIC ISER` write
suppressed: the board went completely deaf — ARP never resolved — and
`Eth_SelfTestRxInterrupt()` correctly returned `ETH_E_TIMEOUT`. A test that
cannot fail proves nothing; this one can.

### What the port has to supply

Interrupt mode needs seven functions beyond the original eight, all guarded by
the same macro in `Eth_Port.h`: `InitTimeBase`, `GetTimeMs`,
`EnableRxInterrupt`, `DisableRxInterrupt`, `EnterCritical`, `ExitCritical`,
`Sleep`. Bringing the stack up on a new device therefore stays an
eight-function job, with interrupts as a deliberate second step taken once
frames are known to move.

### Two things that are easy to get wrong

**The vector's name is `ENET_2_Handler`, not `EMAC_2_Handler`.** The device
header renamed the enumerators to `EMAC_x`; the startup code's vector table
did not. It is the startup code's spelling that must match. Using the modern
name compiles, links without complaint, and quietly leaves entry 107 pointing
at `Default_Handler` — the symptom is "the interrupt never fires", with
nothing wrong to see in the source.

**`NVIC IPR` is a byte array.** Interrupt 107 lives at `0xE000E46B`, which no
32-bit store can reach. The System Control Space is Strongly-Ordered memory,
where an unaligned access is a fault rather than something the core fixes up.
Writing it as a word does not set a wrong priority — it takes an exception
inside `Eth_Start()`, so `startResult` is never assigned; and since `ETH_OK`
is zero, the zeroed diagnostic block then reports **every stage as having
succeeded**. The board looks perfectly initialised in the debugger and is deaf
on the wire. `App_Diag` now stamps every verdict to `ETH_E_STATE` up front so
that "never reached" says so.

### Link supervision

Polled mode refreshed the PHY every 256 loop passes, using pass count as a
proxy for time. Once the core sleeps, that proxy breaks completely — on a
quiet segment there are no passes, so a cable pulled while nothing is arriving
would never be noticed. Interrupt mode times the poll against
`Eth_Port_GetTimeMs()`, backed by SysTick at 1 kHz, every
`ETH_CFG_LINK_POLL_MS` (200 ms).

SysTick also bounds the sleep at one millisecond, so the loop turns at least
1000 times a second whatever the traffic. Measured on the board: 101,613
passes against 101,740 ms — the loop is idle, not spinning.

### Measured

| | |
|---|---|
| 30 + 200 pings, 10 at the 1472-byte MTU edge | **0% loss** |
| Flood, 200 rapid pings | 199/200, ring overflow (`RBU`) hit and recovered |
| Interrupts vs frames | 121 interrupts, 126 frames — coalescing works |
| Spurious interrupts | 0 |

---

## 7. UDP

Socket-less, because there is no allocator: ports are bound to callbacks in a
fixed table (`ETH_CFG_UDP_MAX_PORTS`, default 4).

```c
Eth_Udp_Bind(7U, &MyCallback);
Eth_Udp_Send(peerIp, peerPort, myPort, data, length);
```

**The payload a callback receives is borrowed.** It addresses the live receive
descriptor and dies the instant the callback returns. Copy anything that must
outlive the call. This is the easiest thing here to get wrong, because storing
the pointer appears to work for as long as traffic is light.

### Three details that are easy to get wrong

**The Length field counts the header.** Its minimum legal value is 8, not 0 -
so `length - 8` on a field of 3 wraps to 65531 in `uint16_t` arithmetic, and
that becomes a 64 KB read from a 1536-octet buffer. The check is before the
subtraction, never after. Case 4 of the self test is exactly this, and the
negative control confirms nothing else catches it.

**A checksum of zero means "not computed"** and RFC 768 requires it to be
accepted unverified. The natural implementation - compute, compare against
zero - rejects precisely the datagrams the standard says to accept.

**A computed checksum of zero is transmitted as 0xFFFF**, because zero on the
wire already means something else. The two are equal in ones-complement
arithmetic, so the peer verifies either. It happens to roughly one datagram in
65536, which is why it must be deliberate: get it wrong and the stack works
perfectly until it doesn't.

### The one behaviour worth knowing before you rely on it

`Eth_Udp_Send()` returns `ETH_E_NO_DATA` when ARP has no entry for the
destination. With no allocator there is nowhere to hold a datagram while
resolution completes, so **the first datagram to any unresolved peer is not
sent** - a request goes out and the caller must retry. Replying from inside a
receive callback never hits this, because the sender was learned from the
frame that just arrived.

### Measured

| | |
|---|---|
| Echo, 13 lengths from 0 to 1472 | byte-identical, 0 failures |
| 500 × 1024-byte round trips | 500/500 in 772 ms |
| 1473 bytes (fragments at the host) | correctly unanswered |
| Unbound port | silent, `rxUdpNoPort` counts it |
| Self test, 13 malformed/boundary cases | all pass; fails at case 4 with the length check removed |

Counters live in `Eth_NetStats` (`rxUdp`, `rxUdpNoPort`, `rxUdpBadSum`) and
`App_Diag` (`udpRxCount`, `udpRxBytes`, `udpMinLen`, `udpMaxLen`,
`udpSelfTestCase`).

---

## 8. TCP

`Eth_Tcp.{h,c}`: RFC 9293, with RFC 6298 (retransmission timer), RFC 5681
(slow start, congestion avoidance, fast retransmit and recovery), RFC 896
(Nagle), RFC 5961 (RST and SYN validation) and RFC 1337 (RSTs in TIME-WAIT
ignored). All eleven states; passive and active open; the active, passive and
simultaneous close; TIME-WAIT held for 2·MSL. `ETH_CFG_TCP_MAX_CONNS`
connections (2 by default) and `ETH_CFG_TCP_MAX_LISTENERS` listening ports.

```c
Eth_Tcp_Listen(7U, &OnEvent);                    /* passive open            */
Eth_Tcp_Connect(ip, port, &OnEvent, &conn);      /* active open, needs ARP  */
Eth_Tcp_Send(conn, data, len, &queued);          /* into the send ring      */
Eth_Tcp_Recv(conn, buf, len, &got);              /* out of the receive ring */
Eth_Tcp_Close(conn);                             /* FIN, from any state     */
Eth_Tcp_Abort(conn);                             /* RST                     */
```

`OnEvent(conn, event)` reports `ACCEPTED`, `CONNECTED`, `CONNECT_FAILED`,
`DATA`, `SENT` (ring space freed by an ACK), `PEER_CLOSED`, `CLOSED` and
`ABORTED`. The callback may call any of the functions above; every step of
segment processing re-reads the block afterwards.

Absent, on purpose: window scaling (the window is at most the 8 KB ring),
SACK, timestamps, the urgent pointer, path-MTU discovery, and any route that
is not the local subnet. Each is defined to degrade rather than fail when
missing.

### Decisions worth knowing

**Every connection owns two rings.** The send ring holds everything from the
oldest unacknowledged octet to the newest queued, so it *is* the
retransmission queue: an RTO re-reads it at SND.UNA, an ACK drops from its
tail. The receive ring's free space is the window the board advertises, less
the length of any segment held aside out of order - a lesson from the loss
tests, not the design. One out-of-order slot of one MSS per connection; a
second gap costs the peer a retransmission.

**SND.MAX, as in BSD.** The zero-window probe is sent one octet beyond
SND.NXT without moving it. If the peer takes the octet its ACK is still
acceptable, because acceptability is judged against SND.MAX; if the peer
discards it, the next segment starts at the same place and carries the octet
again. A FIN enters a zero window regardless: a bare FIN is how the peer
learns nothing more is coming.

**RTT in scaled fixed point.** `srtt8` and `rttvar4` hold SRTT×8 and
RTTVAR×4 so RFC 6298's gains are shifts; a validity flag rather than
`srtt == 0` marks the first sample, because on a 1 kHz tick a LAN round trip
is often 0 ms. RTO is clamped to [1 s, 60 s]; a retransmission clears the
sample in progress (Karn) and doubles the RTO.

**Loss is injectable.** `Eth_Tcp_TestSetDrop(tx, rx)` discards every tx-th
segment sent and rx-th received, and `Eth_Tcp_TestGetTrace()` returns the
last 32 segments in and out. Both compile only with
`ETH_CFG_TCP_TEST_HOOKS`; the demo binds UDP port 9 to a text control port
(`stats`, `info n`, `trace n`, `close n`, `connect port`, `drop tx rx`) so a
test can arm the injector and read the counters without a debugger.

**The peer's hardware address is captured from its SYN** for a passive open
and from the ARP cache for an active one, and kept in the block, so a
connection cannot be broken by the four-entry cache evicting its peer.

### How it was proven

The criteria were written before the code, in `doc/tcp-design.md`, in
three tiers with a negative control each, and every one was run:

* **Tier A, 23 cases on the board, no cable**, on every boot: the self test
  plays the peer, captures every emitted segment, and drives the timers
  through an injectable clock. `App_Diag.tcpSelfTestCase` must read 0.
* **Tier B, seven wire tests against Windows 10**: echo at fifteen sizes
  from 1 to 8192, 256 KB bulk each way, the board closing first, the board as
  client, two clients at once, 90 s idle, and a 300-connection flood.
* **Tier C, five loss tests against the same Windows**, with the board
  discarding 1 in 20 outbound, 1 in 20 inbound, 1 in 5 both ways, the SYN-ACK,
  and its own FIN.
* **Negative controls**: no RTO doubling fails A4; a constant window fails
  A12; no retransmission fails A4 and stalls C1 on the wire. (The constant
  window did *not* fail the bulk wire test, because the echo drains the ring
  as fast as the wire fills it. That is recorded, not hidden.)

The tests changed the code nine times; the list is in the design page's
outcome section. The largest was outside TCP: the MAC's receive descriptor
ring was four entries and dropped about 300 frames per 256 KB on a clean
cable, invisibly repaired by Windows. It is sixteen now, and the drop counter
reads 0 on the same transfer.

### Measured

| | |
|---|---|
| Handshake, passive | 2 ms |
| Board as client, trigger to connected | 5 ms |
| Echo, 1 to 8192 octets, 15 sizes | byte-identical; 8192 in 28 ms |
| Bulk, 256 KB each way, clean cable | 0.93 s, 549 KB/s aggregate, 0 retransmits, 0 MAC drops |
| Two clients, 64 KB each | both byte-identical, 1.9 s |
| 1 in 20 outbound dropped, 256 KB | 16 losses, all by fast retransmit, 0.95 s |
| 1 in 20 inbound dropped, 256 KB | 64 duplicate ACKs sent, 17 held out of order, 4.5 s |
| 1 in 5 both ways, 64 KB | 15 RTO retransmissions, 15 backoffs, no abort, 52 s |
| 300 connections, pool of 2 | 20 served, 280 refused, 0 unresolved |
| Idle 90 s | still connected |
| TIME-WAIT | freed at 60 s exactly |

---

## 9. DHCP and the default route

`Eth_Dhcp.{h,c}`, RFC 2131 and 2132. DISCOVER, OFFER, REQUEST, ACK with the
BROADCAST flag set (a station with no address cannot be sent a unicast);
options 1, 3, 6, 12, 50, 51, 53, 54, 55, 58, 59 and 61; renewal at T1 by
unicast to the server, rebinding at T2 by broadcast, the address given up
when the lease runs out or a NAK arrives; DISCOVER backing off 1, 2, 4, 8,
16 s. If no lease has arrived after `ETH_CFG_DHCP_FALLBACK_MS` the static
configuration is applied and the search continues; a lease that arrives
later replaces it. Whenever an address is applied the board announces it
with ARP (RFC 5227), which is what lets a host with several link-local
interfaces find a freshly configured board without probing the wrong ones
first.

The address, mask and gateway are run-time state now: `Eth_Net_SetAddress()`
sets them, `Eth_Net_GetNetmask()` and `Eth_Net_GetGateway()` read them.
`Eth_Ipv4_NextHop()` is the entire routing table - on the subnet, the host
itself; off it, the gateway; neither, `ETH_E_NO_ROUTE` - and both
`Eth_Udp_Send()` and `Eth_Tcp_Connect()` go through it, so a TCP connection
to a peer beyond the router simply carries the router's hardware address. A
datagram addressed to a broadcast is delivered only to a port bound with
`Eth_Udp_BindEx(port, cb, true)`, which DHCP is; never to ICMP or TCP, so
one broadcast cannot make every board on the segment answer.

### Measured

Against `tools/dhcp_server.py` on the PC's USB adapter, which logs every
message with a millisecond timestamp:

| | |
|---|---|
| Boot to DISCOVER | 1.5 s (the link comes up first) |
| DISCOVER to ACK | 5 ms |
| Renewal, 40 s lease | a unicast REQUEST every 20.1 s; the first at 20.5 s |
| Fallback with no server | static address at 8 s, DISCOVER continuing at 1, 2, 4, 8, 16, 16 s |
| Server started later | the board moved from the fallback to the lease on its next DISCOVER |
| Lease expiry with the server gone | address dropped at 40 s, fallback 8 s later |
| Routing, 100 datagrams to an off-subnet address | 126 unicast frames counted at the PC's adapter (100 routed, the rest replies and ARP) |
| The same with a lease that names no router | `ETH_E_NO_ROUTE`, 15 frames (replies and ARP only) |
| Ping at the leased address, no warm-up | 3 of 3, 3 ms |

Two things about the bench, so the numbers are not misread. Windows keeps
the strong host model: a datagram for one of its addresses arriving on
another of its adapters is discarded before any socket sees it, which is
why the routing oracle is the adapter's frame counter and not a listener.
And a PC with several link-local adapters (VMware adds two) sends to a new
169.254.x.x neighbour on whichever adapter it tries first; the ARP
announcement above is what makes a fresh lease reachable at once.

---

## 10. The HTTP status page

`src/App_Http.{h,c}`: HTTP/1.0 on port 80. `GET /` is a page with the
station's addresses, the DHCP state and lease, every MAC, IP, UDP and TCP
counter, both connection blocks and the server's own counts, refreshing
every 5 s; `GET /stats` is the same as one line of text for a script; HEAD
is honoured; anything else is 404; a request line that never comes gets 408
after 3 s and one that cannot be parsed gets 400. Absolute-form request
lines (`GET http://host/ HTTP/1.1`, what a proxy sends) are accepted, as
RFC 7230 requires - the browser sandbox used during development talks
through one, and half its requests were 400 until they were.

**The server does not close first.** Whoever closes a TCP connection first
holds TIME-WAIT for 2 MSL, a minute here; a server with two blocks that
closed first would refuse the third request for that minute. The response
says `Connection: close` and the server waits for the client's FIN, closing
itself only if the client lingers past 3 s. A hundred sequential requests
therefore leave both blocks free, not in TIME-WAIT.

### Measured

| | |
|---|---|
| `GET /` from PowerShell | 200, `text/html`, 3.8 KB, the counters on it agree with the UDP control port |
| 100 sequential requests | 100 of 100, 2.1 s, both blocks free afterwards |
| 8 requests launched at once | all 8 served, 1.5 s |
| `GET /nothing` | 404 |
| Silence for 3 s | `408 Request Timeout`, block freed |
| Garbage | `400 Bad Request` |

---

## 11. The protocol tests on the PC

`host/build_host.sh` compiles `eth/net/*.c` unchanged with the MinGW gcc
already on this machine, `host/` standing in for the MAC (a buffer to lend,
a counter for frames) and the port (the C library clock), and runs the UDP,
TCP and DHCP self tests - 14, 23 and 7 cases - in under a second. The same
warning flags as the target build, and the exit status is the number of
failing suites. It proves the protocol logic and nothing about the port,
the MAC or the interrupt; those are the board's to prove, and it does, on
every boot. The negative control from section 8 - no RTO doubling - fails
at case 4 on the PC exactly as it does on the board.

---

## 12. Soak, and the tools

`tools/` holds everything that drives the board from the PC:

| script | what |
|---|---|
| `tcp_tier_b.ps1` | the seven wire tests, `-Only B3` for one |
| `tcp_tier_c.ps1` | the five loss tests; arms the injector over UDP |
| `http_tests.ps1` | the six HTTP cases |
| `tcp_capture.ps1` | three exchanges from the board's trace ring, for the teaching document |
| `tcp_soak.ps1 -Minutes N` | a cycle of echo, bulk, board-as-client, loss and HTTP, repeated, stopping at the first failure |
| `dhcp_server.py` | a DHCP server that serves only the board's MAC and logs everything |
| `gdb_halt.py` | halt the running board after N seconds and print a report, without a reset |
| `gdb_halt_on_deaf.py`, `deaf_dump.gdb` | run the board under gdb and halt it the moment it stops answering, then dump its state (section 16) |
| `pi_tests.py`, `pi_internet_test.py` | the Linux-peer and internet batteries, run on a Raspberry Pi (section 13) |
| `pi_restart_loop.sh`, `pi_revert.sh` | restart the Pi's overnight loop; undo the Pi bench setup |

All of them talk to UDP port 9 on the board, a text control port compiled
only with `ETH_CFG_TCP_TEST_HOOKS`: `stats`, `info n`, `trace n`, `ip`,
`route a.b.c.d`, `gw a.b.c.d`, `udpsend a.b.c.d port n`, `close n`,
`connect port`, `drop tx rx`, `dns name`, `tcpget a.b.c.d port [host]`,
`sntp a.b.c.d`, `clients`. Leave the hooks off in anything that is not a
test bench: the port answers anyone who can reach UDP 9.

**A test tool corrupted the device it was testing.** The control port's
reply was built in a 512-octet buffer by a formatter that checked only the
key; a `trace 14` reply is about 840 octets. Every trace read wrote the
difference past the buffer, the board did not fault, and some minutes later
it stopped answering with its diagnostics turned to garbage. Finding it
took halting the running core without a reset (`gdb_halt.py`, and the P&E
server's `-attachonly`) to see that the main loop was fine and the memory
was not. The buffer is 1400 octets now and every write is bounded. The
lesson belongs in this file because it is the general one: a test hook is
code on the device, and it gets the same discipline as the code it tests.

### Soak

Run on 10 September 2026 against the final firmware, `tcp_soak.ps1` at
169.254.158.50 with the DHCP server holding a one-hour lease:

| | |
|---|---|
| First run | 489 cycles in 11 min, stopped by its own rule: one MAC drop outside the loss phase in the whole run, against a criterion of none. The rule was too strict for a 16-entry receive ring under Windows bursts; it now records such drops and fails only above 1 per 100 cycles. |
| Second run | 1049 cycles in 24 min, no failure: every echo byte-exact, 4 retransmissions per cycle from the injected loss, 0 aborts, 0 transmit failures, 1 MAC drop outside the loss phase, both blocks idle after every cycle. |
| Overnight | 6091 cycles from 21:39 to 23:56 with no failure, ended by moving the cable to the Raspberry Pi bench; `doc/soak_2026-09-10.log` is its record and `doc/dhcp_2026-09-10.log` the DHCP server's. |

A cycle is about 1.3 s, so an hour is about 2700 connections.


---

## 13. The Raspberry Pi bench: a real router, the internet, Linux as the peer

On the second day the board's cable moved to a Raspberry Pi on the same
Wi-Fi, driven over SSH from the PC that keeps the debugger. The Pi's eth0
is 192.168.7.1/24 with no gateway; dnsmasq leases the board 192.168.7.50
and names the Pi as router and name server; the kernel forwards and NATs
to Wi-Fi. `tools/pi_internet_test.py` and `tools/pi_tests.py` run there;
the criteria and every number are in `doc/TEST_PLAN.md` Tier 6.

What it proved that Windows could not:

* **The default route leads to the internet.** The board resolved
  `example.com` through the name server its lease named, fetched the page
  from Cloudflare's server with a `200`, and set its clock from a public
  time server to the same second as the Pi. The capture shows the same
  SYN leaving eth0 from the board and wlan0 from the Pi after NAT. Three
  small clients in `src/App_Client.c` (DNS, HTTP GET, SNTP) exist for this.
* **A standard DHCP server.** dnsmasq, 1.3 ms from DISCOVER to ACK.
* **A conforming peer.** Linux closes without a RST, so the board reaches
  TIME-WAIT on the peer's FIN alone, and refuses SYNs to a full pool are
  taken at face value: 299 of 300 refused in 0.2 s.
* **Loss, delay and reordering from the peer's side**, with `tc netem`: 5 %
  random loss toward the board, 100 ms of delay (the board's SRTT settled
  at 101 ms), 25 % reordering, and 200 ms with loss on both sides. Every
  transfer byte-exact, none aborted.
* **A capture as the oracle.** tshark over the whole run: 0 bad checksums
  from the board, every RST it sent answered a SYN with no free block.

The Linux-peer batteries also run as an overnight loop on the Pi
(`~/bench/soak_loop.sh`, log `~/bench/soak_pi.log`; copies under
`doc/pi_bench/`). Its record on 11 September: 258 rounds and 4377 verdicts
with no failure between 02:29 and 17:04, after one stop in round 11 of the
previous attempt that turned out to be a packet dropped by the Pi's own
NIC plus a harness bug that had silently disabled the capture. Both are
written up in `doc/TEST_PLAN.md` Tier 6. Two things learned there and
worth carrying: the MAC's `mrxd` counter records the receive ring running
dry, not a lost frame (1079 frames on the wire, 1079 received, 8 ticks),
and tcpdump cannot overwrite its own earlier capture file under `/tmp`.

The netem cases are the first tests of the round-trip estimator against
real delay rather than a synthetic clock, and the reordering case is the
first time the out-of-order slot was exercised by something other than
loss. Neither found a defect. The negative control for the estimator - a
build with it frozen - fails Tier A at boot on the arithmetic case and fails N2 with a zero estimate, while the transfer still completes at the 1 s floor; that is why the estimator is asserted directly and not through completion alone.

---

## 14. Values that must not drift

These were established empirically on the board and later confirmed against
the manufacturer's published pin-mux data for the part. Every one of them
produces a silent, misleading failure when wrong.

| Signal | Pad | `MSCR.SSS` | `IMCR` | `IMCR.SSS` |
|---|---|---|---|---|
| MDIO | PTD16 | **3** | 291 | 2 |
| MDC | PTD17 | **3** | - | - |
| TXD0 | PTB5 | 1 | - | - |
| TXD1 | PTB4 | 1 | - | - |
| TX_EN | PTE9 | 6 | - | - |
| REF_CLK | PTC0 | input | 296 | 4 |
| RXD0 | PTD9 | input | 294 | 3 |
| RXD1 | PTD8 | input | 295 | 3 |
| RX_DV | PTC15 | input | 292 | 2 |
| RX_ER | PTC16 | input | 293 | 1 |

Clocks, in `Eth_Port_SelectEmacClocks()`:

- `MC_CGM MUX_7/8/9` `SELCTL = 0x18` (`EMAC_RMII_TX_CLK`)
- **`MUX_7` and `MUX_8` `DIV = 1`, i.e. divide by TWO** - 50 MHz reference in,
  25 MHz to the core. `MUX_9` (timestamp) is `DIV = 0`.
- The divider is written **before** the source select.
- `MC_ME PRTN2_COFB1 REQ32` enables the EMAC register interface. That is a
  separate thing from the functional clocks above, and having only it is what
  makes `DMA_MODE.SWR` hang forever.

Three traps, each of which cost real time:

1. **MDIO is `SSS = 3`, not 2.** The schematic's per-pad function list shows
   it at position 2. That list omits unassigned slots, so a printed index is a
   *lower bound* on the encoding and never equal to it.
2. **`DSE` and `SRC` do not exist on some of these pads.** Writing them is
   harmless, but *verifying* a pad by reading back the value you asked for
   reports a false hardware fault.
3. **The EMAC clock dividers are ÷2.** With ÷1 the DMA completes every
   descriptor, the driver counts frames transmitted, and not one bit reaches
   the wire.

---

## 15. Limits

Deliberate omissions, not oversights:

- **TCP has no window scaling, SACK or timestamps** - see section 8. On a
  LAN with an 8 KB window that costs nothing measurable; across a long fat
  pipe it would. Two connection blocks by default, TIME-WAIT included;
  raise `ETH_CFG_TCP_MAX_CONNS` at about 18 KB of SRAM each.
- **No duplicate address detection.** The board announces an address after
  it applies it (RFC 5227's announcement) but does not probe for a conflict
  first, and never sends DHCPDECLINE.
- **One subnet and one default route.** Off-subnet traffic goes to the
  gateway; there is no routing table, no ICMP redirect handling, and no
  path-MTU discovery. A link-local prefix is not treated as always on-link.
- **No IP fragmentation or reassembly.**
- **Transmit completion is polled**, deliberately. It is not on the critical
  path, and an interrupt for it would double the state shared between the two
  contexts. Receive is interrupt-driven - see section 6.
- **Clock constants assume the FIRC reset default of 48 MHz**, because nothing
  here initialises the clock tree. This is no longer taken on trust:
  `Eth_Port_EnableMacClock()` reads MC_CGM MUX_0 back and refuses to start with
  `ETH_E_HARDWARE` if the core or CSR clock is not what the constants claim -
  so a PLL brought up without also updating `ETH_PORT_CORE_CLOCK_HZ` and
  `ETH_PORT_CSR_CLOCK_HZ` now fails loudly at init instead of silently
  shortening every delay, including the KSZ8091's 500 µs minimum reset hold.
  `Eth_Port_ClockSnapshot` holds the registers it judged, for the debugger.
  Set `ETH_PORT_CLOCK_CHECK` to 0 to remove the check; that emits a `#warning`,
  deliberately.

---

## 16. Known issues

Open, and worth knowing before a board is left on a network unattended:

1. **The board once stopped answering on a home network** ([#1](https://github.com/ashishverma2614/s32k344-ethernet-stack/issues/1)). On 11 September
   2026, after about ten minutes of a browser reloading the status page every
   five seconds on a busy home LAN, the board stopped answering everything,
   ARP included, and never recovered on its own. The cause was not found:
   no debugger was attached at the time, and the failure has not been seen
   on either test bench in thousands of cycles. `tools/gdb_halt_on_deaf.py`
   with `tools/deaf_dump.gdb` exist to catch it: they run the board under
   gdb, halt it the moment it stops answering, and print the fault
   registers, the DMA state and every counter.
2. **Two connection slots fill up under a browser** ([#2](https://github.com/ashishverma2614/s32k344-ethernet-stack/issues/2)). A browser reloading the
   page opens several connections at once, including spare ones that send
   nothing. The server closes an idle connection after 3 s, and because the
   server closed first, that slot then waits 60 s in TIME-WAIT, as TCP
   requires. With two slots the page is refused for about a minute at a
   time. The planned fix: abort idle connections instead of closing them,
   which needs no TIME-WAIT; stop the favicon request; and raise
   `ETH_CFG_TCP_MAX_CONNS` to 4.
3. **The status page calls a near miss a loss** ([#3](https://github.com/ashishverma2614/s32k344-ethernet-stack/issues/3)). Its "Receive ring full
   (frames lost)" row counts the times the receive ring ran dry. The MAC's
   own FIFO usually holds the frame meanwhile, so most of those frames are
   not lost; see `rxDropped` in `eth/mac_eqos/Eth_Mac_Eqos.h`.

---

## 17. License

Copyright (c) 2026 Ashish kumar Verma.

Released under the MIT license; the full text is in [LICENSE](LICENSE). Every
source file carries the same notice in its header. In short: anyone may use,
copy, modify and distribute this code, including commercially, provided the
copyright notice and the license text are kept.

---

## 18. Trademarks and names

S32K, S32 Design Studio and FRDM are trademarks of NXP B.V. KSZ8091 is a
Microchip Technology product. DesignWare is a trademark of Synopsys, Inc.
Arm and Cortex are trademarks of Arm Limited. P&E and Multilink belong to
P&E Microcomputer Systems. Raspberry Pi is a trademark of Raspberry Pi Ltd.
They are named only to identify the hardware and tools this code runs on and
was tested with. This project is independent and is not affiliated with,
sponsored by or endorsed by any of them.
