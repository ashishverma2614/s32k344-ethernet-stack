<!-- SPDX-License-Identifier: MIT. Copyright (c) 2026 Ashish kumar Verma. -->

**A COURSE BUILT AROUND ONE BOARD**

# Networking From The Wire Up

*Everything between a copper wire and a working `ping` — explained from nothing, and anchored at every step to the board on your desk.*

| | |
|---|---|
| Board | FRDM-A-S32K344 |
| MAC address | 02:00:00:00:00:01 |
| IP address | 169.254.100.50 |
| PHY | KSZ8091 · 100M full |
| Round trip | ≈1 ms |

## 1. Two machines, one wire

*By the end: you can name the four separate problems that any network has to solve, and say why they are separate.*

Put two computers on a desk and run a wire between them. You want one to send the word *hello* to the other. It sounds like one problem. It is actually four, and almost everything confusing about networking comes from people mixing them up.

**First: get a bit across.** A wire carries voltage, not information. To send a `1` you have to agree what a `1` looks like electrically — how many volts, for how long — and the receiver has to know exactly when to look. Get the timing wrong by a fraction and you read the wrong bit.

**Second: know who it is for.** A desk with two machines is easy. Add a third and the wire becomes a shared room where everyone hears everything. Now every message needs a name on it, and every machine needs a name.

**Third: know if it arrived, and in one piece.** Electrical noise flips bits. The receiver needs a way to tell a corrupted message from a good one — otherwise it acts on garbage.

**Fourth: know what it means.** Even a perfectly delivered pile of bytes is meaningless until sender and receiver agree that *these* bytes are a filename and *those* are a length.

> **Every one of these has a different right answer, and the answers change at different rates. That is the entire reason networking is built in layers.**

> [!NOTE]
> **On your board**
>
> All four are already solved and running. Problem 1 is the KSZ8091 chip and the 50 MHz clock. Problem 2 is the MAC address `02:00:00:00:00:01`. Problem 3 is a 4-byte checksum the hardware appends and checks. Problem 4 is the code in `eth/net/`. This document takes them one at a time.

## 2. Why layers exist

*By the end: you can explain what a layer actually is, and why swapping Wi-Fi for a cable changes nothing above it.*

A layer is a piece of the problem with a promise attached. Each layer promises the layer above it one specific service, and in exchange it does not care at all what the layer above is doing.

Ethernet promises: *give me up to 1500 bytes and the name of a machine on this wire, and I will deliver those bytes to it, or lose them entirely — I will never hand over a corrupted copy.* That is the whole contract. Ethernet does not know what your bytes mean and does not care.

IP sits on top and promises something different: *give me bytes and the address of a machine anywhere in the world, and I will get them there — probably.* IP builds a global reach out of many local hops.

The payoff is that each layer can be replaced without touching the others. Your board speaks Ethernet over copper. Swap in Wi-Fi and every line of your IP, ARP and ICMP code stays exactly as it is, because none of it ever knew there was copper.

### Encapsulation: layers in the actual bytes

Layers are not just a diagram. They are physically visible in the bytes on the wire. Each layer wraps the layer above it in a header, like putting a letter in an envelope and that envelope in a bigger one.

![Encapsulation: a 32-byte ping payload gains an ICMP header, then an IP header, then an Ethernet header and trailer, ending as a 74-byte frame on the wire.](img/wire-up-fig01.svg)

*Figure 1. A 32-byte `ping` becomes a 74-byte frame. Each layer wraps the one above and **never looks inside it**. The Ethernet hardware moves 74 bytes and has no idea any of it is a ping.*

Read that diagram backwards and you have the receiver's job: strip the Ethernet header, hand the rest to IP; strip the IP header, hand the rest to ICMP; strip the ICMP header, and what remains is the 32 bytes someone sent you.

## 3. Electricity becomes bits

*By the end: you can explain what a PHY does, why a clock wire exists, and how 2 wires carry 100 million bits a second.*

At the bottom is a physical fact: a voltage on copper. Turning that into reliable bits is a genuinely hard analogue problem, and it is why a separate chip exists to do it.

### The PHY

The **PHY** (physical layer transceiver) is the chip that speaks electricity on one side and digital logic on the other. Yours is a Microchip **KSZ8091**. On the cable side it drives and senses differential voltages on twisted pairs; on the chip side it hands your microcontroller plain digital bits.

It also does the things you never think about: detecting whether a cable is plugged in, and **auto-negotiation** — a conversation with the device at the other end where they agree on speed and duplex. That is what produces "100 Mbps full duplex" on your board.

> [!WARNING]
> **The thing that surprises people**
>
> The PHY and the MAC are *different chips* with a bus between them. Almost every "the link is up but no data moves" problem lives on that bus, not in the cable. On your board that bus is called RMII.

### RMII: ten wires, and why

RMII stands for Reduced Media Independent Interface — "reduced" because an earlier version needed twice as many wires. Here is what actually connects your MCU to the PHY.

![RMII wiring: the S32K344 MAC connects to the KSZ8091 PHY over transmit, receive, clock and management wires; the PHY connects through magnetics to the RJ45 socket.](img/wire-up-fig02.svg)

*Figure 2. Data flows on the coloured wires. The dashed 50 MHz **REF_CLK** is what makes them readable; the bottom pair is a separate side-channel for asking the PHY about itself. **MDIO works even when the datapath is completely dead** — which is exactly why it is the first thing to test.*

### Why there has to be a clock

The transmit wires are just two voltages. Held high, they are indistinguishable from ten thousand identical `1` bits. Something must say *now* — and that is REF_CLK, ticking 50 million times a second. On each tick, both sides sample the two data wires together.

Two bits per tick, 50 million ticks per second, is 100 million bits per second. That is where the "100" in 100BASE-TX comes from, and it is why RMII needs a 50 MHz clock and not a 100 MHz one.

> [!NOTE]
> **On your board**
>
> The transmit pins are `PTB5`, `PTB4` and `PTE9`; receive is `PTD9`, `PTD8`, `PTC15`, `PTC16`; the clock arrives on `PTC0`. Every one of those had to be routed to the right internal function before a single byte could move — and a wrong value produced a link that came up perfectly while no data crossed at all.

## 4. The Ethernet frame

*By the end: you can read a frame byte by byte, and explain why 02:00:00:00:00:01 is a legitimate address to invent.*

A **frame** is one delivery. It has a header saying who it is for and who it is from, the data, and a checksum. That is all.

![Ethernet frame layout: 6-byte destination, 6-byte source, 2-byte EtherType, 46 to 1500 bytes of payload, and a 4-byte frame check sequence.](img/wire-up-fig03.svg)

*Figure 3. The **Type** field is the hinge of the whole design: two bytes that tell the receiver which piece of software to hand the payload to. `0x0800` means IPv4, `0x0806` means ARP.*

### MAC addresses

Six bytes, globally unique, normally burned into the chip at the factory. The first three identify the manufacturer; the last three are their serial number.

But two bits in the very first byte change the meaning entirely:

![Anatomy of the MAC address 02:00:00:00:00:01, showing bit 0 as the individual-versus-group flag and bit 1 as the locally-administered flag.](img/wire-up-fig04.svg)

*Figure 4. Your board's address is invented, not bought — and the **locally administered** bit is what makes that legitimate rather than a collision risk.*

### Two sizes that matter

**The minimum is 46 bytes of payload.** Send fewer and the hardware pads with zeros. This is a fossil from the era of shared coaxial cable: a frame had to be long enough to still be transmitting when a collision came back down the wire. Nobody uses shared coax now; the rule remains.

**The maximum is 1500 bytes.** This is the **MTU**, and it is the origin of a number you have already seen: subtract a 20-byte IP header and an 8-byte ICMP header and you get `1472` — the largest `ping -l` your board answers.

> [!WARNING]
> **Why padding is dangerous**
>
> Because of the 46-byte minimum, a small packet arrives *longer* than it really is. If your code trusts the frame length instead of the length in the IP header, it processes padding as data. Your stack gets this right: it derives payload length from the IP header, never from the frame.

## 5. Rings and DMA

*By the end: you can explain how a frame gets from the wire into memory without the CPU copying it.*

At 100 Mbit/s a full frame arrives in 120 microseconds. A CPU that had to catch every byte as it landed would do nothing else. So it does not: the Ethernet controller writes directly into memory by itself. That is **DMA**.

The CPU and the DMA engine coordinate through a **descriptor ring** — a small circular array where each entry says "here is a buffer" and, crucially, *who owns it right now*.

![A four-entry receive descriptor ring. Two descriptors are owned by the DMA and empty, two hold received frames owned by the CPU.](img/wire-up-fig05.svg)

*Figure 5. One bit — **OWN** — is the entire handover protocol. The DMA fills a descriptor and clears OWN; your code reads it and sets OWN again. Nothing else is needed, and nothing else is safe.*

When all four fill up because your software was too slow, the DMA has nowhere left to write and stops. That condition has a name — **receive buffer unavailable** — and recovering from it means handing back a descriptor and nudging the hardware to look again. Your driver does that on every release, which is why a flood test drops one packet and then recovers instead of going deaf. With the bigger ring the board runs today the frame usually waits in the MAC's own FIFO while the engine is stopped and is not lost at all; the counter still ticks, so read it as near misses, not losses (measured: 1079 frames on the wire, 1079 received, 8 ticks).

> [!NOTE]
> **On your board**
>
> Sixteen receive descriptors and eight transmit. It began as four and four, and under a flood of 300 rapid pings you saw exactly the picture above: the ring filled, one packet was lost, the engine restarted itself, and the next 40 pings were flawless. TCP made the cost visible: Windows sends six full frames back to back, 125 µs apart, and a four-entry ring dropped about 300 of them per 256 KB — silently repaired by Windows, at the price of throughput. At sixteen the drop counter reads zero.

## 6. IP and addresses

*By the end: you can explain why IP exists when Ethernet already delivers, and work out whether two addresses are on the same network.*

Ethernet already delivers to a named machine. So why another layer?

Because Ethernet only works *on one wire*. MAC addresses have no structure that says where a machine is — they are serial numbers. To reach a machine three networks away, you would need every switch on earth to know every MAC address on earth. That does not scale.

IP addresses are structured. `169.254.100.50` splits into a **network** part and a **host** part, and the split is set by the **netmask**. That structure is what lets a router say "everything starting 169.254 goes that way" without knowing any individual machine.

![Applying the netmask 255.255.0.0 to 169.254.100.50 and 169.254.158.209 yields the same network, 169.254.0.0, so the two are on the same wire.](img/wire-up-fig06.svg)

*Figure 6. Every send starts with this test. Same network means "shout down the wire"; different network means "give it to the gateway". **It is a bitwise AND, nothing more.***

### What is in the IP header

| Field | `Bytes` | What it is for |
|---|---|---|
| Version & header length | `1` | Always `0x45` here: IPv4, 20-byte header |
| Total length | `2` | **The authoritative length.** Trust this, not the frame size |
| Identification, flags, offset | `4` | Fragmentation — splitting a big packet across several frames |
| Time to live | `1` | Decremented by every router; at zero the packet dies. Stops loops |
| Protocol | `1` | `1` = ICMP, `6` = TCP, `17` = UDP |
| Header checksum | `2` | Covers the header only — *not* your data |
| Source, destination | `8` | Four bytes each |

Note the **Protocol** field. It plays exactly the same role for IP that EtherType plays for Ethernet: one number saying which piece of software gets the payload. You will see this pattern at every layer.

> **Each layer needs exactly one field saying "what is inside me". Find that field and you understand the layer's place in the stack.**

### Where an address comes from

Nobody types 169.254.100.50 into a laptop. A host that joins a network asks for an address, and the asking is a protocol of its own: **DHCP**. The host has no address yet, so it shouts: a *DISCOVER* to everyone, from 0.0.0.0. A server answers with an *OFFER*: an address, a mask, a router, and how long the lease lasts. The host *REQUESTs* that offer, the server *ACKs* it, and from then on the host renews the lease when half of it has run out. Four messages, all carried in UDP, all of them needing to work before the host has an address to receive them at, which is why every one is a broadcast.

> [!NOTE]
> **On your board**
>
> Your board does this now. A small DHCP server on the laptop logged the whole exchange: DISCOVER, OFFER, REQUEST and ACK inside five milliseconds of the board booting, then a renewal every 20 s on a 40 s lease. If no server answers within eight seconds the board falls back to the static 169.254.100.50 and keeps asking. The router it is given is where anything off its own subnet is sent, which is the only routing this stack has: one subnet, one default.

## 7. ARP, the missing link

*By the end: you can explain the gap between an IP address and a deliverable frame, and why your first UDP send can fail.*

Here is a problem the last two chapters created. You want to send to `169.254.158.209`. But to put a frame on the wire you need a *MAC* address, and nothing so far tells you which one belongs to that IP.

**ARP** — Address Resolution Protocol — fills exactly that gap, by asking everyone.

![ARP exchange: the board broadcasts a who-has request to every station, and only the owner replies directly with its MAC address.](img/wire-up-fig07.svg)

*Figure 7. A question shouted to the whole wire; an answer sent to one station. This is also how your laptop learned your board's address — **which is why `arp -a` showing `02-00-00-00-00-01` proves the board actually replied.***

ARP is not carried inside IP. It sits directly in an Ethernet frame with EtherType `0x0806` — it has to, because it is the thing that makes IP possible in the first place.

> [!NOTE]
> **On your board**
>
> This explains a behaviour you have already met. `Eth_Udp_Send()` returns `ETH_E_NO_DATA` when ARP has no cached entry: with no memory allocator there is nowhere to park your datagram while the question and answer travel, so the send fails and you retry. Replying from inside a receive callback never hits it — the sender's address arrived with the frame.

## 8. What ping really is

*By the end: you can say exactly what those 32 bytes are and why the reply must echo them unchanged.*

**ICMP** is IP's own maintenance channel — the layer talking about itself rather than carrying anyone's data. Ping uses two of its messages: *echo request* (type 8) and *echo reply* (type 0).

The rule is almost comically simple: **send back exactly what you received, with the type changed from 8 to 0.** The identifier, the sequence number and every byte of payload come back untouched.

That is what makes ping a real test rather than a formality. The sender knows precisely what it sent; if one byte comes back wrong, something on the path corrupted it. *The sender's own memory is the oracle* — no trust in the responder is required.

Here is a real request, byte for byte:

```text
0000  02 00 00 00 00 01  00 00 5e 00 53 10  08 00
      └ to your board ──┘  └ from laptop ───┘  └ IPv4

000e  45 00 00 3c  1a 2e 00 00  40 01  b8 c1
      │  │  └ 60 total │        TTL 64 │  └ header checksum
      │  └ no options  └ id        proto 1 = ICMP
      └ IPv4, 20-byte header

001a  a9 fe 9e d1   a9 fe 64 32
      └ 169.254.158.209  └ 169.254.100.50

0022  08 00  4d 5a  00 01  00 2a
      │      │      │      └ sequence 42
      │      │      └ identifier
      └ type 8 = echo request, code 0

002a  61 62 63 64 65 66 67 68 …   32 bytes: "abcdefgh…"
    
```

Every field there is something from the last four chapters. The first 14 bytes are chapter 4. The next 20 are chapter 6. The `08 00` at offset `0x0022` is this chapter. The trailing letters are Windows filling space so the packet has a size.

> [!WARNING]
> **A thing that will mislead you**
>
> When `ping` reports *"Reply from 169.254.158.209: Destination host unreachable"*, that address is **your own laptop**, not the board — it is your machine reporting that ARP failed. It counts as "received" in the summary line. During this project that once looked like 55% packet loss when the true figure was 100%. Always check `arp -a`, not the loss percentage.

## 9. Ports and UDP

*By the end: you can explain what a port adds that an IP address does not, and why the UDP checksum covers fields it never sends.*

An IP address identifies a machine. But a machine runs many programs, and a packet arriving at your laptop has to reach the right one. That is what a **port** is: a 16-bit number naming a conversation endpoint *within* a machine.

UDP is the thinnest possible layer that adds ports. Eight bytes, and almost no promises.

![The UDP header is eight bytes; the checksum additionally covers a twelve-byte pseudo-header of IP addresses, protocol and length that is never transmitted.](img/wire-up-fig08.svg)

*Figure 8. The pseudo-header is a checksum-only construct: twelve bytes that exist purely to be summed. **Get this wrong and everything works on your desk** — because both machines compute the same wrong answer only if they make the same mistake, which they will not.*

### Three details that catch everyone

**The Length field counts the header.** Its smallest legal value is 8, not 0. Take a length of 3, subtract 8 in 16-bit arithmetic, and you get 65531 — which, used as a payload size, reads 64 KB out of a 1.5 KB buffer. This is a real class of security bug, and it is why your stack checks the value *before* subtracting.

**A checksum of zero means "I did not compute one."** UDP over IPv4 lets the sender skip it. The obvious implementation — compute the checksum, compare against the stored field — rejects exactly the datagrams the standard says to accept.

**A computed checksum of zero is transmitted as `0xFFFF`.** Zero already means something else. In this arithmetic the two values are equal, so the receiver is satisfied either way — but only one of them says what you meant. It happens to about one datagram in 65,536: rare enough to work perfectly right up until it doesn't.

> [!NOTE]
> **On your board**
>
> Port 7 runs an echo service. When you sent 13 different payload lengths and every byte came back identical, Windows had already verified the checksum on each reply — so a wrong pseudo-header would have shown up as silence, not as bad data. *The test was checked by something outside the board.*

## 10. TCP, on the wire

*By the end: you can read a TCP exchange segment by segment, say why a lost segment is noticed twice over, and explain what the board does about it. Every number in this chapter was captured from your board.*

UDP promises almost nothing: your datagram may vanish, arrive twice, or arrive after one you sent later. For many things that is fine.

TCP promises a **stream**: every byte arrives, exactly once, in the order you sent it. Everything difficult follows from making that true over a network that offers none of it.

| To promise this | You must build | In your stack |
|---|---|---|
| Nothing is lost | Keep every unacknowledged byte and resend it: a timer, and a guess at how long is too long | an 8 KB send ring per connection; a timer set from measured round trips |
| Order is preserved | Hold early arrivals until the gap fills | one segment held aside per connection |
| No duplicates | Number every byte and remember what you have seen | 32-bit sequence numbers, one per byte |
| Do not drown the receiver | A window the receiver advertises and you must respect | the free space of an 8 KB receive ring |
| Do not drown the network | Congestion control: infer capacity from loss, back off | a congestion window from 4 segments, halved on loss |

### Reading a capture

The board remembers the last 32 segments it sent or received, and hands them over on request. Each line below is one segment: the direction (`R` received from the laptop, `T` sent by the board), the time in milliseconds since boot, the flags, the sequence number, the acknowledgement number, and the number of bytes of data. That is nearly the entire TCP header. Read it slowly once and every later capture reads itself.

### One connection, start to finish

The laptop connected to the board's echo service, sent 100 bytes, got them back, and then the board was told to close first. Here it is, with the numbers shortened to their last three digits once you have seen them whole.

| `t (ms)` | `dir` | `flags` | `seq` | `ack` | `data` | what it means |
|---|---|---|---|---|---|---|
| `37054` | `R` | `SYN` | `562574697` | `-` | `0` | "I want to talk; my numbering starts at 562574697." |
| `37054` | `T` | `SYN ACK` | `783817414` | `…698` | `0` | "Agreed; mine starts at 783817414. I have your SYN, so I expect …698 next." |
| `37055` | `R` | `ACK` | `…698` | `…415` | `0` | "I have yours too." Connected, in one millisecond. |
| `37092` | `R` | `ACK PSH` | `…698` | `…415` | `100` | 100 bytes, numbered …698 to …797. |
| `37092` | `T` | `ACK PSH` | `…415` | `…798` | `100` | The echo, and in the same segment: "I have everything up to …797, send …798 next." |
| `37134` | `R` | `ACK` | `…798` | `…515` | `0` | The laptop has the echo: …415 + 100 = …515. |
| `37159` | `T` | `FIN ACK` | `…515` | `…798` | `0` | "I have nothing more to send." The FIN takes number …515 itself. |
| `37160` | `R` | `ACK` | `…798` | `…516` | `0` | "Noted." The laptop may still send; this is a half-open state. |
| `37175` | `R` | `FIN ACK` | `…798` | `…516` | `0` | "Neither have I." |
| `37175` | `T` | `ACK` | `…516` | `…799` | `0` | Done. The board now waits a minute before reusing this pair of ports, in case a straggler arrives. |

![Sequence diagram of one TCP connection between the laptop and the board: three-way handshake, 100 bytes each way, and the four-segment close started by the board.](img/wire-up-fig09.svg)

*Figure 9. Ten segments, 121 ms. **A SYN and a FIN each cost one sequence number** though they carry no data: that is why …697 becomes …698 before any byte moves, and why the close is acknowledged with …516 and …799.*

Two things to notice. Every segment the board sends carries an acknowledgement, and it is the acknowledgement that does the real work: it says "I have everything before this number", and the sender uses it to throw away what it no longer needs to keep. And the close is *four* segments, not two, because each direction of the stream is closed on its own. After the board's FIN the laptop could have gone on sending for as long as it liked.

### Loss, and the two ways to notice it

Now the same board echoing 12000 bytes, with a test hook that throws away every fourth segment it sends. The laptop's stack is unmodified Windows. The board is sending nine segments of 1460 bytes; the fourth one never leaves.

| `t (ms)` | `dir` | `seq` | `ack` | `data` | what it means |
|---|---|---|---|---|---|
| `13845` | `R` | `-` | `…901` | `0` | Three acknowledgements in the same millisecond, all saying "…901 next". The laptop got segments 5, 6 and 7 and is repeating that segment 4 is missing. **Three identical ACKs are the signal.** |
| `13845` | `R` | `-` | `…901` | `0` |  |
| `13845` | `R` | `-` | `…901` | `0` |  |
| `13847` | `T` | `…901` | `-` | `1460` | **Fast retransmit**, 2 ms after the third duplicate: the board resends segment 4 without waiting for any timer. |
| `14868` | `T` | `…901` | `-` | `1460` | The hook threw that one away too (it was the eighth segment). Nothing came back, so 1021 ms later the **timer** fires and the board resends again. The timer was set to one second: the round trip it measured, with a floor. |
| `14910` | `R` | `-` | `…897` | `0` | Progress: …897 is 2996 bytes further on. The laptop had been holding segments 5 and 6 and released them the moment 4 arrived. |
| `17068` | `T` | `…897` | `-` | `1460` | Another loss, no duplicates to trigger on; the timer again, now **2 s**. |
| `21268` | `T` | `…121` | `-` | `1460` | The timer again, now **4 s**. |
| `29468` | `T` | `…121` | `-` | `1460` | And again, **8 s**. The interval doubles each time: a network that keeps losing is a network that wants less, not more. |
| `29470` | `R` | `-` | `…469` | `0` | All 12000 bytes acknowledged. Every byte arrived exactly once, 16 s later than it would have on a clean cable. |

> **A lost segment is noticed twice over: quickly, by the receiver repeating itself, and slowly, by a timer that doubles until it is answered. The first is how most losses are repaired; the second is the one that cannot be fooled.**

> [!WARNING]
> **Why the doubling matters**
>
> The doubling is not politeness. If every host on a congested network resent at a fixed rate, the retransmissions themselves would keep it congested for ever; this was learned on the real Internet in 1986, when throughput between two buildings 400 metres apart fell by a factor of a thousand. Backing off exponentially is what let the network recover, and every TCP since has done it.

### When the handshake itself is lost

The test hook can also drop the board's reply to a SYN. The laptop connects, and for 1.5 s nothing the board sends gets out.

| `t (ms)` | `dir` | `flags` | what it means |
|---|---|---|---|
| `32010` | `R` | `SYN` | The laptop asks. |
| `32010` | `T` | `SYN ACK` | The board answers; the hook discards it. |
| `33016` | `R` | `SYN` | Windows asks again after one second. It has its own timer. |
| `33016` | `T` | `SYN ACK` | Answered again, lost again. |
| `33067` | `T` | `SYN ACK` | The board's own timer, one second after its first reply. Lost. |
| `35028` | `R` | `SYN` | Windows again, two seconds later this time. |
| `35028` | `T` | `SYN ACK` | The hook was switched off at 1.5 s; this one arrives. |
| `35030` | `R` | `ACK` | Connected, 3.02 s after the first attempt. The application saw a slow connect, nothing else. |

Both ends have a timer for the handshake, and either one alone would have completed it. That redundancy is typical: TCP was designed by people who assumed the other end might be slow, broken, or lying, and every mechanism has a second one behind it.

### The window

Look back at the first capture: the laptop advertises a window of 64240 bytes, the board 8192. The window is the receiver saying "I have room for this much more", and the sender never has more than that in flight. The board's number is exactly the free space in its receive ring: it is measured, not chosen, and it shrinks as data arrives faster than the application reads it, down to zero if it must. A sender facing a zero window sends one probing byte now and then until the window opens; a receiver that read a little does not announce it until the space is worth a segment. Both of those rules exist because the naive versions produce a stream of tiny segments, and both were found by people who shipped the naive version first.

> [!NOTE]
> **Where your stack stands**
>
> It has TCP, every row of the table above, and it was proved the way this chapter reads: 23 cases against a synthetic peer on every boot, seven wire tests against Windows, five loss tests with the board discarding its own segments, and a deliberate defect for each tier to show the tests could fail. The design, the criteria written before the code, and every number are in the companion page `tcp-design.md`.
>
> Two applications sit on it now. The status page you may have seen in a browser is served by this TCP on port 80, and the address you typed to reach it came from DHCP: the board asked the network for an address, mask and router, and renews the lease every 20 s. Chapter 12 has the file map.
>
> And on the second day the cable moved to a Raspberry Pi acting as a router. The board resolved `example.com` through the name server its lease named, fetched the page from a server on the internet with a `200 OK` in 0.3 s, and set its clock from a public time server to the same second as the Pi. Every chapter of this document was in that one exchange: ARP for the router, an IP packet with a far-away destination handed to the router's hardware address, a UDP question to port 53, and a TCP stream to port 80 that crossed the internet and came back.

## 11. One ping, end to end

*By the end: everything above is one continuous story.*

You type `ping 169.254.100.50`. Here is every step, with the chapter each one comes from.

![End-to-end trace of one ping: ARP resolution, frame construction, transmission, interrupt-driven receipt, reply construction and return, taking about one millisecond in total.](img/wire-up-fig10.svg)

*Figure 10. Every step here is a chapter of this document. **The ARP exchange happens once**; the 24 later pings in a run skip straight to the frame.*

## 12. Your stack, mapped

*By the end: you can open any file in your project and say which chapter it implements.*

Everything in this document exists as a file on your disk. This is the map.

| Chapter | Layer | File | What it does |
|---|---|---|---|
| `03` | Physical | `eth/port/s32k344/` | Pin mux, clocks, PHY reset — the ten wires |
| `03` | Physical | `eth/phy/Eth_Phy_Ksz8091.c` | Talks to the PHY over MDIO; auto-negotiation |
| `04, 05` | Ethernet | `eth/mac_eqos/Eth_Mac_Eqos.c` | Descriptor rings, DMA, frame in and out |
| `04` | Ethernet | `eth/net/Eth_Net.c` | Frame header, EtherType dispatch, checksums |
| `07` | Glue | `eth/net/Eth_Arp.c` | IP ↔ MAC resolution and the cache |
| `06` | IP | `eth/net/Eth_Ipv4.c` | Header parse and build, protocol dispatch |
| `08` | ICMP | `eth/net/Eth_Icmp.c` | Echo request in, echo reply out |
| `09` | UDP | `eth/net/Eth_Udp.c` | Ports, pseudo-header checksum, port table |
| `06` | Glue | `eth/net/Eth_Dhcp.c` | Asking the network for an address, and keeping the lease alive |
| `10` | TCP | `eth/net/Eth_Tcp.c` | The stream: rings, timers, windows, all eleven states, and the loss injector that proves them |
| `10` | Application | `app/App_Http.c` | A status page over HTTP, the first thing built on the stream |
| `—` | All | `eth/Eth_If.c` | The front door: init, start, the main loop |

The ordering is not arbitrary. Each file only knows about the one below it, which is what let you bring the board up one layer at a time — MDIO first, then loopback, then link, then ARP, then ping. When something broke, the layer that failed told you where to look.

> **That is the real payoff of layering. Not elegance — diagnosability.**

### Where to go next

Read `Eth_Icmp.c` first. It is the shortest complete protocol in the project: receive, validate, build a reply, send. Once that file reads easily, `Eth_Udp.c` is the same shape with ports added, and `Eth_Arp.c` is the same shape again with a cache.

Leave `Eth_Mac_Eqos.c` until last. It is the largest file and the one furthest from the ideas — it is mostly register programming, and it makes far more sense once you already know what a frame is and why a ring exists.

---

Written against the working stack on FRDM-A-S32K344: MAC `02:00:00:00:00:01`, IP `169.254.100.50/16`, KSZ8091 PHY at 100 Mbit/s full duplex, interrupt-driven receive on IRQ 107, ARP + IPv4 + ICMP + UDP + DHCP + TCP, and an HTTP status page on top. Every number in this document was measured on that board.

Copyright (c) 2026 Ashish kumar Verma. Released under the MIT license.
