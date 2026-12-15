/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * @file    Eth_Cfg.h
 * @brief   Compile-time configuration for the Ethernet stack.
 *
 * This is the only file a user is expected to edit. Everything tunable lives
 * here; no other file contains a policy decision or a board-specific value.
 *
 * All sizing is static. There is no dynamic allocation anywhere in the
 * stack, which keeps the memory footprint provable at link time and avoids
 * the MISRA prohibition on heap use (Rule 21.3).
 */
#ifndef ETH_CFG_H
#define ETH_CFG_H

#include "Eth_Types.h"

/* ---------------------------------------------------------------------- */
/* Descriptor rings and buffers                                           */
/* ---------------------------------------------------------------------- */

/** Number of receive descriptors. Must be a power of two and at least 2. */
#define ETH_CFG_RX_RING_LEN         (16U)

/** Number of transmit descriptors. Must be a power of two and at least 2. */
#define ETH_CFG_TX_RING_LEN         (8U)

/**
 * Octets per DMA buffer.
 *
 * Rounded up to a cache-line multiple so that a flush or invalidate of one
 * buffer can never disturb a neighbour. 1536 is the usual choice: it holds a
 * maximum untagged frame and is a multiple of 32.
 */
#define ETH_CFG_BUFFER_SIZE         (1536U)

/* ---------------------------------------------------------------------- */
/* Station identity                                                        */
/* ---------------------------------------------------------------------- */

/**
 * Station MAC address.
 *
 * The second nibble of the first octet is 2, marking this as a locally
 * administered unicast address. Using a globally unique address would
 * require an OUI assignment, and using a random one risks a collision on a
 * shared segment.
 */
#define ETH_CFG_MAC_ADDR_0          (0x02U)
#define ETH_CFG_MAC_ADDR_1          (0x00U)
#define ETH_CFG_MAC_ADDR_2          (0x00U)
#define ETH_CFG_MAC_ADDR_3          (0x00U)
#define ETH_CFG_MAC_ADDR_4          (0x00U)
#define ETH_CFG_MAC_ADDR_5          (0x01U)

/**
 * Static IPv4 address, host byte order. 169.254.100.50
 *
 * A link-local (RFC 3927) address, chosen so the board can be reached over a
 * direct cable to a USB-Ethernet adapter with NO configuration on the host.
 * Windows gives such an adapter an automatic 169.254.x.x/16 address when no
 * DHCP server answers, so board and host land on the same subnet by default.
 *
 * The alternative - putting the board on the LAN subnet, e.g. 192.168.0.50,
 * and plugging it into a router - also works and is what to use when the host
 * reaches the board over Wi-Fi rather than a direct cable. It was avoided here
 * because this host is already on 192.168.0.0/24 over Wi-Fi, and giving a
 * second interface an address on the same subnet makes the route ambiguous.
 *
 * Nothing here does duplicate address detection, so pick something unlikely to
 * collide.
 */
#define ETH_CFG_IPV4_ADDR           (0xA9FE6432UL)   /* 169.254.100.50 */

/** Subnet mask, host byte order. 255.255.0.0 for the link-local /16. */
#define ETH_CFG_IPV4_NETMASK        (0xFFFF0000UL)   /* 255.255.0.0    */

/**
 * Default gateway, host byte order, 0 for none. Anything off the subnet is
 * sent to this address's hardware address; with 0 it is refused with
 * ETH_E_NO_ROUTE. Replaced by the router a DHCP lease names.
 */
#ifndef ETH_CFG_IPV4_GATEWAY
#define ETH_CFG_IPV4_GATEWAY        (0x00000000UL)
#endif

/* ---------------------------------------------------------------------- */
/* Protocol features                                                       */
/* ---------------------------------------------------------------------- */

/** Answer ARP requests and maintain a small cache. */
#ifndef ETH_CFG_ENABLE_ARP
#define ETH_CFG_ENABLE_ARP          (1)
#endif

/** Answer ICMP echo requests, so the board responds to ping. */
#ifndef ETH_CFG_ENABLE_ICMP
#define ETH_CFG_ENABLE_ICMP         (1)
#endif

/** Entries in the ARP cache. Each costs 12 octets. */
#define ETH_CFG_ARP_CACHE_LEN       (4U)

/* ---------------------------------------------------------------------- */
/* Timing                                                                  */
/* ---------------------------------------------------------------------- */

/** Microseconds to hold the PHY in reset. KSZ8091 requires at least 500. */
#define ETH_CFG_PHY_RESET_HOLD_US   (1000U)

/** Microseconds to wait after releasing PHY reset before using MDIO. */
#define ETH_CFG_PHY_RESET_WAIT_US   (10000U)

/** Milliseconds to wait for auto-negotiation before giving up. */
#define ETH_CFG_AUTONEG_TIMEOUT_MS  (5000U)

/** Iterations to spin on a busy hardware bit before declaring a timeout. */
#define ETH_CFG_HW_SPIN_LIMIT       (1000000UL)

/* ---------------------------------------------------------------------- */
/* Interrupts                                                              */
/* ---------------------------------------------------------------------- */

/**
 * Let the DMA receive interrupt announce arriving frames.
 *
 * One, the default, is interrupt-driven receive, and it is what has been
 * brought up and measured on hardware. The receive ring is NOT polled: the
 * DMA raises RI on the EMAC receive vector, the handler records the event,
 * and Eth_MainFunction() drains the ring only when an event is outstanding.
 * Between frames the core sleeps in Eth_Port_Sleep().
 *
 * That "only when an event is outstanding" is not an optimisation, it is the
 * property that makes the mode falsifiable. If the vector were never reached,
 * nothing would ever drain the ring and the interface would go completely
 * deaf - so a working ping is by itself proof that the interrupt fired. A
 * design that polled the ring as well would pass its own test whether or not
 * the interrupt worked, which is exactly the sort of oracle this project has
 * already been burned by once.
 *
 * Zero selects the older polled mode: no interrupt source is enabled anywhere
 * in the stack, the driver runs in a single context, and Eth_MainFunction()
 * drains the ring on every pass whether or not anything arrived. It is kept
 * because it needs nothing from the port beyond the original eight functions
 * - no vector, no NVIC, no time base - so it remains the right first step
 * when bringing this stack up on a new device. Interrupt mode additionally
 * requires the seven functions guarded by this macro in Eth_Port.h.
 *
 * Transmit completion stays polled in both modes, deliberately: it is not on
 * the critical path, and an interrupt for it would double the amount of state
 * shared between the two contexts. Read the concurrency contract in
 * Eth_Mac_Eqos.h before changing any of this - in interrupt mode exactly one
 * driver function may be called from interrupt context and every other one
 * may not.
 *
 * Wrapped in \#ifndef so that a build can select the mode on the command line
 * with -DETH_CFG_ENABLE_RX_INTERRUPT=0 without provoking a macro
 * redefinition warning, which -Werror-clean builds treat as a failure.
 */
#ifndef ETH_CFG_ENABLE_RX_INTERRUPT
#define ETH_CFG_ENABLE_RX_INTERRUPT (1)
#endif

/**
 * Milliseconds between PHY link-state polls in interrupt mode.
 *
 * In polled mode the link is refreshed every ETH_IF_LINK_POLL_DIVISOR passes
 * of Eth_MainFunction(), which is a proxy for time only because the loop
 * never stops turning. Once the core sleeps between frames that proxy breaks
 * completely: on a quiet segment there are no passes at all, so a cable
 * pulled while nothing is being received would never be noticed.
 *
 * Interrupt mode therefore times the poll properly, against
 * Eth_Port_GetTimeMs(). 200 ms is well inside the time any reasonable link
 * partner takes to renegotiate, and costs two MDIO reads - about 26
 * microseconds of spinning - five times a second.
 */
#ifndef ETH_CFG_LINK_POLL_MS
#define ETH_CFG_LINK_POLL_MS        (200U)
#endif

/* ---------------------------------------------------------------------- */
/* UDP                                                                     */
/* ---------------------------------------------------------------------- */

/**
 * Compile the UDP transport.
 *
 * One adds roughly 900 octets of code and the port table below. Zero removes
 * the module entirely, and an arriving UDP datagram is then dropped by the
 * IPv4 layer as an unknown protocol - silently, which is the correct
 * response: an ICMP protocol-unreachable would let anyone use this station
 * to send traffic to a forged source address.
 */
#ifndef ETH_CFG_ENABLE_UDP
#define ETH_CFG_ENABLE_UDP          (1)
#endif

/**
 * Ports that may be bound at once.
 *
 * Each entry costs eight octets and one comparison per received datagram.
 * The table is scanned linearly, which is the fastest arrangement at this
 * size - a binary search over four entries loses to the branch it saves.
 */
#ifndef ETH_CFG_UDP_MAX_PORTS
#define ETH_CFG_UDP_MAX_PORTS       (4U)
#endif

/**
 * Compile the UDP receive-path self test.
 *
 * Roughly 700 octets of code that runs once at start-up and then never
 * again. Kept in the default build because what it covers - malformed
 * lengths, absent and wrong checksums, port 0 - cannot be reached from a
 * host socket at all, so switching it off does not move that testing
 * elsewhere, it removes it.
 */
#ifndef ETH_CFG_UDP_SELFTEST
#define ETH_CFG_UDP_SELFTEST        (1)
#endif

/* ---------------------------------------------------------------------- */
/* DHCP                                                                    */
/* ---------------------------------------------------------------------- */

/**
 * Compile the DHCP client (RFC 2131). With it on, the station starts with
 * no address and asks for one; ETH_CFG_IPV4_ADDR, _NETMASK and _GATEWAY
 * become the fallback that is applied if no server answers within
 * ETH_CFG_DHCP_FALLBACK_MS, and are replaced by a lease that arrives later.
 * With it off, the static values are the configuration.
 */
#ifndef ETH_CFG_ENABLE_DHCP
#define ETH_CFG_ENABLE_DHCP         (1)
#endif

/**
 * How long the client searches before the static configuration is applied
 * as a fallback, milliseconds. Eight seconds covers three DISCOVERs at
 * 1, 2 and 4 s; a bench with no server still gets a usable board quickly.
 */
#ifndef ETH_CFG_DHCP_FALLBACK_MS
#define ETH_CFG_DHCP_FALLBACK_MS    (8000U)
#endif

/** Host name sent in option 12, so the server's log can name this board. */
#ifndef ETH_CFG_DHCP_HOSTNAME
#define ETH_CFG_DHCP_HOSTNAME       "s32k344"
#endif

/**
 * Compile the DHCP self test: message construction and the whole state
 * machine against synthetic replies, with the clock injected. Sends nothing.
 */
#ifndef ETH_CFG_DHCP_SELFTEST
#define ETH_CFG_DHCP_SELFTEST       (1)
#endif

/* ---------------------------------------------------------------------- */
/* TCP                                                                     */
/* ---------------------------------------------------------------------- */

/**
 * Compile TCP. The file comment of Eth_Tcp.h lists precisely what is and is
 * not implemented; the short version is that everything RFC 9293 marks MUST
 * for a host is present except the urgent pointer, and the optional
 * extensions - window scaling, SACK, timestamps - are not.
 */
#ifndef ETH_CFG_ENABLE_TCP
#define ETH_CFG_ENABLE_TCP          (1)
#endif

/**
 * Connections that may exist at once, in any state including TIME-WAIT.
 *
 * Each costs a send ring, a receive ring, one MSS of out-of-order storage
 * and a control block - about 18 KB at the defaults below. A SYN arriving
 * with every block in use is refused with a reset; the listener survives.
 */
#ifndef ETH_CFG_TCP_MAX_CONNS
#define ETH_CFG_TCP_MAX_CONNS       (2U)
#endif

/**
 * Listening ports that may be open at once.
 */
#ifndef ETH_CFG_TCP_MAX_LISTENERS
#define ETH_CFG_TCP_MAX_LISTENERS   (2U)
#endif

/**
 * Send ring per connection, octets. A power of two, so the index wrap is a
 * mask. Everything from the oldest unacknowledged octet to the newest one
 * queued lives here; this is the retransmission queue, and the largest
 * amount that can be in flight to one peer. Sized so that the initial
 * congestion window (RFC 5681: about three segments at 1460) fits with
 * room to queue behind it; a ring of one segment would make every
 * transfer stop-and-wait.
 */
#define ETH_CFG_TCP_SND_BUF         (8192U)

/**
 * Receive ring per connection, octets. A power of two. Its free space is
 * the window this station advertises - so this number is also the largest
 * window a peer will ever be offered.
 */
#define ETH_CFG_TCP_RCV_BUF         (8192U)

/**
 * Maximum segment size this station advertises and will send.
 *
 * 1460 is the Ethernet MTU less the two 20-octet headers, and the peer's
 * own MSS option lowers it further for a given connection. Also the size of
 * the out-of-order slot, since that holds one segment.
 */
#define ETH_CFG_TCP_MSS             (1460U)

/**
 * Retransmission timer bounds, milliseconds. RFC 6298: an initial RTO of one
 * second, a floor of one second (a lower floor is common on LANs, but the
 * RFC's is kept because this stack's timer tick is coarse), and a ceiling
 * of sixty.
 */
#define ETH_CFG_TCP_RTO_INITIAL_MS  (1000U)
#define ETH_CFG_TCP_RTO_MIN_MS      (1000U)
#define ETH_CFG_TCP_RTO_MAX_MS      (60000U)

/**
 * Consecutive retransmissions of the same data before the connection is
 * abandoned. With doubling from one second this is about four minutes of
 * trying, which is what RFC 9293 3.8.3 calls the user timeout.
 */
#define ETH_CFG_TCP_MAX_RETRIES     (8U)

/**
 * SYN retransmissions before an active open is reported as failed. Fewer
 * than the data limit: a peer that does not answer a SYN is usually simply
 * not there.
 */
#define ETH_CFG_TCP_SYN_RETRIES     (4U)

/**
 * Maximum segment lifetime, milliseconds. TIME-WAIT holds a block for twice
 * this. RFC 9293 says two minutes; thirty seconds is the usual engineering
 * value on a LAN, and holds the block for one minute instead of four.
 */
#define ETH_CFG_TCP_MSL_MS          (30000U)

/**
 * Ceiling on the zero-window probe interval, milliseconds. The interval
 * starts at the RTO and doubles.
 */
#define ETH_CFG_TCP_PERSIST_MAX_MS  (60000U)

/**
 * Compile the self test: the conformance cases of the design document,
 * driven against a synthetic peer with the emitter in capture mode and an
 * injectable clock. Runs once at start-up, before any listener exists.
 */
#ifndef ETH_CFG_TCP_SELFTEST
#define ETH_CFG_TCP_SELFTEST        (1)
#endif

/**
 * Compile the test hooks: an injectable clock offset, and a loss injector
 * that discards every Nth segment in either direction so that
 * retransmission can be exercised against a real peer on a cable that
 * loses nothing. Both are inert until armed. Set to zero for a build that
 * ships.
 */
#ifndef ETH_CFG_TCP_TEST_HOOKS
#define ETH_CFG_TCP_TEST_HOOKS      (1)
#endif

/* ---------------------------------------------------------------------- */
/* Diagnostics                                                             */
/* ---------------------------------------------------------------------- */

/**
 * Keep frame and error counters.
 *
 * Cheap, and the difference between "nothing arrives" and "frames arrive and
 * are dropped" is most of the diagnosis on a bring-up.
 */
#define ETH_CFG_ENABLE_STATS        (1)

/* ---------------------------------------------------------------------- */
/* Configuration checks                                                    */
/* ---------------------------------------------------------------------- */

/**
 * Compile-time assertion.
 *
 * Declares an array whose length is negative when the condition is false, so
 * a misconfiguration is a translation error rather than a runtime surprise.
 */
#define ETH_STATIC_ASSERT(cond, tag) \
    typedef char Eth_StaticAssert_##tag[(cond) ? 1 : -1]

ETH_STATIC_ASSERT(ETH_CFG_RX_RING_LEN >= 2U, rx_ring_min);
ETH_STATIC_ASSERT(ETH_CFG_TX_RING_LEN >= 2U, tx_ring_min);
ETH_STATIC_ASSERT((ETH_CFG_RX_RING_LEN & (ETH_CFG_RX_RING_LEN - 1U)) == 0U,
                  rx_ring_pow2);
ETH_STATIC_ASSERT((ETH_CFG_TX_RING_LEN & (ETH_CFG_TX_RING_LEN - 1U)) == 0U,
                  tx_ring_pow2);
ETH_STATIC_ASSERT(ETH_CFG_BUFFER_SIZE >= (ETH_FRAME_MAX + 4U), buffer_fits);
ETH_STATIC_ASSERT((ETH_CFG_BUFFER_SIZE % 32U) == 0U, buffer_aligned);

/* A mode selector, not a count. The driver only ever tests it against zero,
 * so a value like 2 would quietly select interrupt mode while its author
 * clearly meant something else by it; better to refuse to translate. */
#if (ETH_CFG_ENABLE_TCP != 0)
/* Rings are indexed with a mask, so they must be powers of two. */
ETH_STATIC_ASSERT((ETH_CFG_TCP_SND_BUF & (ETH_CFG_TCP_SND_BUF - 1U)) == 0U, tcp_snd_pow2);
ETH_STATIC_ASSERT((ETH_CFG_TCP_RCV_BUF & (ETH_CFG_TCP_RCV_BUF - 1U)) == 0U, tcp_rcv_pow2);
/* A ring smaller than one segment could never hold a full segment to send
 * or to receive, and the window arithmetic assumes it can. */
ETH_STATIC_ASSERT(ETH_CFG_TCP_SND_BUF >= ETH_CFG_TCP_MSS, tcp_snd_holds_a_segment);
ETH_STATIC_ASSERT(ETH_CFG_TCP_RCV_BUF >= ETH_CFG_TCP_MSS, tcp_rcv_holds_a_segment);
/* The window field is 16 bits and this stack does not scale it. */
ETH_STATIC_ASSERT(ETH_CFG_TCP_RCV_BUF <= 65535U, tcp_rcv_fits_window_field);
/* One MSS plus both headers must fit the frame the MAC can send. */
ETH_STATIC_ASSERT((ETH_CFG_TCP_MSS + 40U + ETH_HDR_LEN) <= ETH_CFG_BUFFER_SIZE, tcp_segment_fits);
ETH_STATIC_ASSERT(ETH_CFG_TCP_MSS <= (ETH_PAYLOAD_MAX - 40U), tcp_mss_fits_mtu);
ETH_STATIC_ASSERT(ETH_CFG_TCP_MAX_CONNS >= 1U, tcp_at_least_one_conn);
ETH_STATIC_ASSERT(ETH_CFG_TCP_MAX_CONNS < 255U, tcp_conn_handle_fits);
ETH_STATIC_ASSERT(ETH_CFG_TCP_RTO_MIN_MS <= ETH_CFG_TCP_RTO_INITIAL_MS, tcp_rto_initial_above_min);
ETH_STATIC_ASSERT(ETH_CFG_TCP_RTO_INITIAL_MS <= ETH_CFG_TCP_RTO_MAX_MS, tcp_rto_initial_below_max);
#endif

#if (ETH_CFG_ENABLE_UDP != 0)
/* A table of zero entries would compile to a zero-length array - undefined
 * behaviour in ISO C - and would silently make every bind fail. Configuring
 * UDP in and then giving it nowhere to put a binding is a mistake worth
 * catching at translation time. */
ETH_STATIC_ASSERT(ETH_CFG_UDP_MAX_PORTS >= 1U, udp_ports_min);

/* The port field doubles as the free-slot marker, so the table is indexed by
 * a uint32_t loop counter; anything approaching 65535 entries would be a
 * configuration error long before it was an arithmetic one. */
ETH_STATIC_ASSERT(ETH_CFG_UDP_MAX_PORTS <= 256U, udp_ports_max);
#endif

ETH_STATIC_ASSERT((ETH_CFG_ENABLE_RX_INTERRUPT == 0) ||
                  (ETH_CFG_ENABLE_RX_INTERRUPT == 1),
                  rx_interrupt_boolean);

#endif /* ETH_CFG_H */
