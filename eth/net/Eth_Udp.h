/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Udp.h
 * \brief   User Datagram Protocol, RFC 768.
 *
 * \details
 * A socket-less UDP for a system with no allocator. Ports are bound to
 * callbacks in a fixed table whose size is set by ETH_CFG_UDP_MAX_PORTS,
 * and a datagram
 * arriving for a bound port is delivered by calling that callback from
 * inside the receive drain.
 *
 * \section eth_udp_borrow The payload is BORROWED
 *
 * The pointer a callback receives addresses the live receive descriptor. It
 * is valid for the duration of the call and not one instruction longer:
 * returning hands the buffer straight back to the DMA, which may overwrite
 * it before the next line of the caller's code runs. A callback that needs
 * the data afterwards must copy it. This is the single most important thing
 * to know about this interface and the easiest to get wrong, because storing
 * the pointer appears to work for as long as traffic is light.
 *
 * \section eth_udp_context What a callback may do
 *
 * It runs in thread context, inside Eth_MainFunction(), not in an interrupt.
 * It may call Eth_Udp_Send() - replying to a request is the normal case -
 * and it may bind or unbind ports. It must not block: the receive ring is
 * four deep, so a callback that spins is dropping frames while it does.
 *
 * \section eth_udp_scope What is deliberately not here
 *
 * No fragmentation or reassembly in either direction, so the largest
 * datagram is ETH_UDP_PAYLOAD_MAX octets. No routing: a destination outside the
 * configured subnet is refused rather than sent to a gateway, because this
 * stack has no gateway to send it to. No multicast group membership.
 *
 * \defgroup eth_udp UDP
 * \{
 */
#ifndef ETH_UDP_H
#define ETH_UDP_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"
#include "Eth_Net.h"
#include "Eth_Ipv4.h"

#if (ETH_CFG_ENABLE_UDP != 0)

#if (ETH_CFG_ENABLE_ARP == 0)
#error "ETH_CFG_ENABLE_UDP needs ETH_CFG_ENABLE_ARP: a unicast datagram \
cannot be sent without resolving the destination to a hardware address, and \
this stack has no static ARP table to fall back on. Enable ARP, or disable UDP."
#endif


/* ====================================================================== */
/* Wire format - RFC 768                                                   */
/* ====================================================================== */

/** \brief Source port, 2 octets. Zero means "no reply expected". */
#define ETH_UDP_OFF_SRC_PORT    (0U)

/** \brief Destination port, 2 octets. */
#define ETH_UDP_OFF_DST_PORT    (2U)

/**
 * \brief Length, 2 octets.
 *
 * \details
 * Counts the UDP header AND the data, which is the detail most often got
 * wrong - it is not a payload length. Its minimum legal value is therefore
 * 8, not 0.
 */
#define ETH_UDP_OFF_LENGTH      (4U)

/** \brief Checksum, 2 octets. Zero means "not computed"; see below. */
#define ETH_UDP_OFF_CHECKSUM    (6U)

/** \brief Octets in the UDP header. */
#define ETH_UDP_HDR_LEN         (8U)

/**
 * \brief Largest payload that fits in one unfragmented datagram.
 *
 * \details
 * 1500 octets of Ethernet payload, less the 20-octet IPv4 header this stack
 * emits (it never emits options) and the 8-octet UDP header: 1472. That is
 * also exactly the largest `ping -l` this stack answers, which is not a
 * coincidence - both are the MTU minus two fixed headers.
 */
#define ETH_UDP_PAYLOAD_MAX     ((uint16_t)(ETH_PAYLOAD_MAX -                \
                                            ETH_IPV4_HDR_MIN_LEN -           \
                                            ETH_UDP_HDR_LEN))

/**
 * \brief Checksum value meaning "the sender did not compute one".
 *
 * \details
 * RFC 768 makes the checksum optional over IPv4, and signals "absent" with
 * an all-zero field. A receiver MUST accept such a datagram without
 * verifying anything - it must not treat zero as a failed checksum, which is
 * what a naive "compare against the computed value" would do.
 */
#define ETH_UDP_CHECKSUM_NONE   (0x0000U)

/**
 * \brief Checksum transmitted when the computed value is zero.
 *
 * \details
 * A computed checksum of zero cannot be sent as zero, because that encoding
 * already means "no checksum". RFC 768 says to send the ones-complement
 * equivalent, 0xFFFF, instead. In ones-complement arithmetic +0 and -0 are
 * the same value, so this is not an approximation; the receiver's sum comes
 * out correct either way.
 *
 * It is rare - roughly one datagram in 65536 - which is exactly why it has
 * to be handled deliberately. A stack that gets it wrong works perfectly
 * until it does not, and the failure looks like random corruption.
 */
#define ETH_UDP_CHECKSUM_ALL_ONES (0xFFFFU)

/* ====================================================================== */
/* Interface                                                               */
/* ====================================================================== */

/**
 * \brief Called when a datagram arrives for a bound port.
 *
 * \param[in] srcIp    Sender's IPv4 address, host order.
 * \param[in] srcPort  Sender's port. May legitimately be 0, meaning the
 *                     sender wants no reply - a callback that replies
 *                     regardless would be sending to port 0.
 * \param[in] dstPort  The bound port this arrived on. Passed so that one
 *                     callback can serve several ports.
 * \param[in] payload  The data, without the UDP header. NULL is never
 *                     passed; a zero-length datagram yields a valid pointer
 *                     with \p length 0.
 * \param[in] length   Payload octets. Normally 0 to #ETH_UDP_PAYLOAD_MAX,
 *                     but do not code as though that were a guarantee on
 *                     receive: the ceiling here is the DMA buffer, not the
 *                     Ethernet MTU. With ETH_CFG_BUFFER_SIZE at 1536 a peer
 *                     emitting an over-long frame can deliver about 1490
 *                     octets. Every length is bounds-checked before it
 *                     reaches you, so this is safe - it is the DOCUMENTED
 *                     CEILING that is approximate, not the memory.
 *
 * \warning \p payload is BORROWED and dies when this function returns. Copy
 *          anything that must outlive the call. See \ref eth_udp_borrow.
 */
typedef void (*Eth_Udp_RxCallbackType)(Eth_Ipv4AddrType srcIp,
                                       uint16_t         srcPort,
                                       uint16_t         dstPort,
                                       const uint8_t   *payload,
                                       uint16_t         length);

/**
 * \brief Clear the port table.
 *
 * \details
 * Called from Eth_Net_Init(). Every binding is dropped, so a callback
 * registered before initialisation does not survive it - which is
 * deliberate: the callback would otherwise be reachable while the addresses
 * it might reply to had changed underneath it.
 */
void Eth_Udp_Init(void);

/**
 * \brief Deliver datagrams for \p port to \p callback.
 *
 * \param[in] port     Port to listen on, 1 to 65535.
 * \param[in] callback Function to call. Must not be NULL.
 *
 * \retval ETH_OK         Bound.
 * \retval ETH_E_PARAM    \p port is 0, or \p callback is NULL. Port 0 is
 *                        reserved by RFC 768 as "no port" and cannot be
 *                        listened on.
 * \retval ETH_E_STATE    \p port is already bound. Rebinding is refused
 *                        rather than silently replacing the callback, so
 *                        that two subsystems claiming the same port is a
 *                        visible error and not a race whose winner depends
 *                        on initialisation order.
 * \retval ETH_E_NO_BUFFER The table is full. Raise #ETH_CFG_UDP_MAX_PORTS.
 */
Eth_ReturnType Eth_Udp_Bind(uint16_t port, Eth_Udp_RxCallbackType callback);

/**
 * \brief As \ref Eth_Udp_Bind, choosing whether datagrams addressed to a
 *        broadcast address are delivered.
 *
 * \param[in] port            Port to listen on.
 * \param[in] callback        Function to call.
 * \param[in] acceptBroadcast true to receive datagrams sent to 255.255.255.255
 *                            or the subnet's directed broadcast. A DHCP
 *                            client needs this; an echo service must not have
 *                            it, or one broadcast makes every board answer.
 * \return As \ref Eth_Udp_Bind.
 */
Eth_ReturnType Eth_Udp_BindEx(uint16_t port, Eth_Udp_RxCallbackType callback, bool acceptBroadcast);

/**
 * \brief Stop delivering datagrams for \p port.
 *
 * \param[in] port Port to release.
 *
 * \retval ETH_OK      Released.
 * \retval ETH_E_PARAM \p port was not bound. Reported rather than ignored,
 *                     because an unbind that silently does nothing usually
 *                     means the caller has the wrong port number.
 *
 * \note Safe to call from inside a receive callback, including for the port
 *       currently being delivered. The delivery in progress completes.
 */
Eth_ReturnType Eth_Udp_Unbind(uint16_t port);

/**
 * \brief Send a datagram.
 *
 * \param[in] dstIp   Destination IPv4 address, host order. The subnet
 *                    broadcast and 255.255.255.255 are both accepted and
 *                    are sent to the Ethernet broadcast address without
 *                    consulting ARP.
 * \param[in] dstPort Destination port, 1 to 65535.
 * \param[in] srcPort Source port to report. May be 0 to tell the peer that
 *                    no reply is expected. Does not have to be bound - a
 *                    fire-and-forget sender need not listen.
 * \param[in] payload Data to send. May be NULL only when \p length is 0.
 * \param[in] length  Payload octets, 0 to #ETH_UDP_PAYLOAD_MAX.
 *
 * \retval ETH_OK          Handed to the MAC.
 * \retval ETH_E_PARAM     A port is 0 where it may not be, \p payload is
 *                         NULL with a non-zero \p length, or \p dstIp is
 *                         not a sendable address.
 * \retval ETH_E_TOO_LONG  \p length exceeds #ETH_UDP_PAYLOAD_MAX. This
 *                         stack does not fragment, so the datagram cannot
 *                         be sent at all rather than being split.
 * \retval ETH_E_NO_DATA   \p dstIp is on this subnet but ARP has no entry
 *                         for it. A request has been sent; retry shortly.
 *                         See the note below - this is the one return the
 *                         caller is most likely to mishandle.
 * \retval ETH_E_NO_BUFFER No transmit descriptor was free.
 * \retval ETH_E_STATE     \p dstIp is outside the configured subnet, and
 *                         there is no gateway to route it to.
 *
 * \note ETH_E_NO_DATA and the first packet to a new peer. With no allocator
 *       there is nowhere to park a datagram while ARP resolves, so instead
 *       of holding it this function sends an ARP request and reports that
 *       the address is not yet known. The consequence is concrete and worth
 *       stating plainly: **the first datagram to any unresolved peer is not
 *       sent.** A caller that retries after a few milliseconds will succeed;
 *       a caller that treats one send as delivery will silently lose its
 *       first message. The alternative - a pending queue - needs ownable
 *       buffers this stack does not have.
 *
 *       Replying from inside a receive callback does not hit this in
 *       practice - but NOT for the reason it is tempting to give. Nothing
 *       in the receive path learns a hardware address from an ordinary
 *       frame: Eth_Arp_Merge() runs only for EtherType 0x0806. The cache is
 *       populated because a peer must ARP for us before it can send us
 *       anything, and answering that request is what fills it.
 *
 *       The distinction matters. A peer whose entry has been evicted - the
 *       cache holds four - can still send to us using its own cache, and a
 *       reply to that datagram WILL return ETH_E_NO_DATA even though a
 *       frame from that peer is in our hands as we fail.
 */
Eth_ReturnType Eth_Udp_Send(Eth_Ipv4AddrType dstIp,
                            uint16_t         dstPort,
                            uint16_t         srcPort,
                            const uint8_t   *payload,
                            uint16_t         length);

/**
 * \brief Handle a received UDP datagram. Called by the IPv4 layer.
 *
 * \param[in] frame The Ethernet frame it arrived in.
 * \param[in] ip    Its parsed IPv4 header. \c payload and \c payloadLength
 *                  already exclude any IP options and any Ethernet padding.
 *
 * \retval ETH_OK      Delivered, or correctly discarded.
 * \retval ETH_E_PARAM The datagram was malformed and was dropped.
 *
 * \note Not for applications. Declared here because the IPv4 layer must
 *       call it.
 */
Eth_ReturnType Eth_Udp_HandleDatagram(const Eth_Net_FrameType   *frame,
                                      const Eth_Ipv4_HeaderType *ip);

/**
 * \brief Ones-complement checksum over the UDP pseudo-header and datagram.
 *
 * \param[in] src    Source IPv4 address, host order.
 * \param[in] dst    Destination IPv4 address, host order.
 * \param[in] datagram UDP header followed by payload.
 * \param[in] length Octets in \p datagram, including the 8-octet header.
 *
 * \return The complemented sum. Never returns 0 for a transmit path to
 *         send verbatim - callers must map 0 to #ETH_UDP_CHECKSUM_ALL_ONES.
 *
 * \details
 * The pseudo-header - source address, destination address, a zero octet, the
 * protocol number and the UDP length - is summed but never transmitted. It
 * exists so that a datagram delivered to the wrong host or the wrong
 * protocol is detected, which the UDP header alone cannot do because it
 * carries no addresses.
 *
 * Exposed rather than kept private so that a receive-side verification and a
 * transmit-side computation cannot drift apart into two subtly different
 * implementations of the same arithmetic.
 */
uint16_t Eth_Udp_PseudoChecksum(Eth_Ipv4AddrType src,
                                Eth_Ipv4AddrType dst,
                                const uint8_t   *datagram,
                                uint16_t         length);

#if (ETH_CFG_UDP_SELFTEST != 0)

/**
 * \brief Check fourteen properties of the UDP receive path and API.
 *
 * \param[out] failedCase Number of the first case that failed, or 0 when all
 *                        passed. NULL is accepted if the number is not
 *                        wanted. The number is the point of this test: it
 *                        says which property broke, which a bare pass/fail
 *                        cannot.
 *
 * \retval ETH_OK          Every case behaved as specified.
 * \retval ETH_E_HARDWARE  A case failed; see \p failedCase.
 * \retval ETH_E_NO_BUFFER The port table was full, so the test could not
 *                         bind and did not run. Raise
 *                         #ETH_CFG_UDP_MAX_PORTS.
 *
 * \details
 * Needs no cable, no link partner and no host. It exists because the inputs
 * that matter most for safety are exactly the ones a host cannot send:
 * Windows and Linux both compute a correct UDP length and checksum, so no
 * test driven from a socket will ever exercise a length of 3, a destination
 * port of 0, or a checksum that does not verify. Those are built here and
 * handed to Eth_Udp_HandleDatagram() directly.
 *
 * Both sides of each boundary are tested, not just the rejecting side. A
 * length of 7 must be refused AND a length of 8 must be accepted; testing
 * only the first is how a check ends up one out in the safe direction and
 * silently discards valid traffic for months.
 *
 * Case 14 is different in kind from the rest and is the one to keep if the
 * others are ever trimmed. Cases 1 to 3 generate their checksums with the
 * same function that verifies them, so they prove only that the arithmetic
 * agrees with itself; case 14 checks it against a constant worked out by
 * hand from RFC 768, which is what makes a corrupted pseudo-header
 * detectable on the bench instead of only on the wire.
 *
 * \note It binds and then releases #ETH_UDP_TEST_PORT, so one table slot
 *       must be free when it runs.
 */
Eth_ReturnType Eth_Udp_SelfTest(uint32_t *failedCase);

#endif /* ETH_CFG_UDP_SELFTEST */

#endif /* ETH_CFG_ENABLE_UDP */

/** \} */ /* end of group eth_udp */

#endif /* ETH_UDP_H */
