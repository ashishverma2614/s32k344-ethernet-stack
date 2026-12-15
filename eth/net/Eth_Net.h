/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Net.h
 * \brief   Protocol layer entry point, shared wire-format helpers and the
 *          internet checksum used by both IPv4 and ICMP.
 *
 * \details
 * This module exists so that the layers below it never have to know what a
 * frame contains. The MAC driver moves octets; this file is where those
 * octets first acquire a meaning. It performs exactly three jobs:
 *
 *  -# It decides whether a received frame is addressed to this station at
 *     all, and drops it if not.
 *  -# It dispatches the surviving frames by EtherType to ARP or to IPv4.
 *  -# It provides the small set of primitives every protocol module needs:
 *     octet-accurate accessors for multi-octet wire fields, MAC address
 *     comparison, a transmit helper pair, and the RFC 1071 checksum.
 *
 * \par Why the wire accessors look the way they do
 * A network header is a byte string with no alignment guarantee. The frame
 * begins at the start of a DMA buffer, so the IPv4 total-length field lands
 * at offset 14+2 = 16 and the source address at 14+12 = 26 - neither is
 * 4-octet aligned, and on Cortex-M a \c uint32_t load from an odd address is
 * either slow or a fault depending on the access. Casting
 * <tt>uint8_t *</tt> to <tt>uint16_t *</tt> would also break the effective
 * type rules the compiler uses for aliasing, and MISRA C:2012 Rule 11.3
 * forbids the cast outright. So every multi-octet field is assembled from
 * individual octets by Eth_Net_ReadBe16() and friends. That has the second
 * benefit of making the code endian-agnostic: there is no \c htons() here
 * because a value built as <tt>(p[0] << 8) | p[1]</tt> is already in host
 * arithmetic order whatever the host's byte order is, and there is no
 * \c endian.h to depend on in a freestanding build.
 *
 * \par Trust model
 * Everything reaching \ref Eth_Net_HandleFrame came off a shared segment and
 * is written by someone else. Nothing in a received frame is believed until
 * it has been bounds-checked against the length the MAC actually delivered.
 * The rule applied throughout the net layer is: check the length, then read
 * the field - never the other way round.
 *
 * \note MISRA C:2012 - the inline helpers below are declared \c static as
 *       Rule 8.10 requires, and are functions rather than function-like
 *       macros as Directive 4.9 advises.
 */
#ifndef ETH_NET_H
#define ETH_NET_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"

/**
 * \defgroup eth_net Protocol layer
 * \brief Frame dispatch, wire-format primitives and the internet checksum.
 * \{
 */

/* ====================================================================== */
/* Ethernet II header layout                                              */
/* ====================================================================== */

/**
 * \defgroup eth_net_hdr Ethernet II header offsets
 * \brief Octet offsets of the fields in an untagged Ethernet II header.
 * \{
 */
#define ETH_NET_OFF_DST         (0U)    /**< Destination MAC, 6 octets.    */
#define ETH_NET_OFF_SRC         (6U)    /**< Source MAC, 6 octets.         */
#define ETH_NET_OFF_TYPE        (12U)   /**< EtherType, 2 octets.          */
/** \} */

/**
 * \brief Bit 0 of the first address octet marks a group (multicast) address.
 *
 * \details
 * IEEE 802 calls this the I/G bit. A broadcast address has it set, so any
 * test for "not a unicast address" is a test of this single bit; there is no
 * need to compare all six octets.
 */
#define ETH_NET_MAC_GROUP_BIT   (0x01U)

/* ====================================================================== */
/* Shared types                                                           */
/* ====================================================================== */

/**
 * \brief A validated view of one received Ethernet frame.
 *
 * \details
 * Built once by \ref Eth_Net_HandleFrame and passed by const pointer to the
 * protocol handlers, so that each handler starts from a header that has
 * already been proven to exist. The addresses are copied into aligned
 * structures rather than referenced in place: six octets is cheap, and it
 * removes every unaligned access from the handlers.
 *
 * \c payload and \c payloadLength describe what follows the 14-octet header.
 * \c payloadLength may include Ethernet padding - a 60-octet minimum frame
 * carrying a 28-octet ARP packet has 18 octets of padding after it - so a
 * handler must use the length field inside its own protocol header, never
 * \c payloadLength, to decide how much data is real.
 */
typedef struct
{
    const uint8_t   *raw;           /**< Whole frame, first octet of the
                                         destination MAC address.          */
    uint16_t         rawLength;     /**< Octets in \c raw, excluding FCS.  */
    Eth_MacAddrType  dst;           /**< Destination MAC address.          */
    Eth_MacAddrType  src;           /**< Source MAC address.               */
    uint16_t         etherType;     /**< EtherType, host arithmetic order. */
    const uint8_t   *payload;       /**< First octet after the header.     */
    uint16_t         payloadLength; /**< Octets available in \c payload,
                                         padding included.                 */
} Eth_Net_FrameType;

/**
 * \brief Protocol layer counters.
 *
 * \details
 * On a bring-up the single most useful question is "did the frame arrive and
 * get thrown away, or did it never arrive at all?". These counters answer it
 * without a debugger. They are updated only when ::ETH_CFG_ENABLE_STATS is
 * non-zero, but the structure always exists so that
 * \ref Eth_Net_GetStats always has something valid to return.
 */
typedef struct
{
    uint32_t rxFrames;      /**< Frames handed to \ref Eth_Net_HandleFrame. */
    uint32_t rxDropped;     /**< Frames discarded for any reason.           */
    uint32_t rxArp;         /**< Well-formed ARP packets accepted.          */
    uint32_t rxIpv4;        /**< Well-formed IPv4 datagrams accepted.       */
    uint32_t rxIcmpEcho;    /**< ICMP echo requests accepted.               */
    uint32_t txReplies;     /**< Reply frames handed to the MAC.            */
    uint32_t txErrors;      /**< Replies that could not be built or sent.   */
    uint32_t rxUdp;         /**< UDP datagrams delivered to a bound port.   */
    uint32_t rxUdpNoPort;   /**< UDP datagrams for an unbound port.         */
    uint32_t rxUdpBadSum;   /**< UDP datagrams failing checksum validation. */
} Eth_Net_StatsType;

/**
 * \brief Selects a counter for \ref Eth_Net_Count.
 *
 * \details
 * The counter block itself is private to Eth_Net.c so that no other module
 * can write an arbitrary value into it. The protocol modules still need to
 * record what they saw, so they name a counter through this enumeration
 * instead of touching the structure.
 */
typedef enum
{
    ETH_NET_CNT_DROPPED = 0,    /**< A frame or datagram was discarded.     */
    ETH_NET_CNT_ARP,            /**< A well-formed ARP packet was accepted. */
    ETH_NET_CNT_IPV4,           /**< A well-formed IPv4 datagram was
                                     accepted.                              */
    ETH_NET_CNT_ICMP_ECHO,      /**< An ICMP echo request was accepted.     */
    ETH_NET_CNT_TX_ERROR,       /**< A reply could not be built or sent.    */
    ETH_NET_CNT_UDP,            /**< A UDP datagram was delivered to a bound
                                     port.                                  */
    ETH_NET_CNT_UDP_NO_PORT,    /**< A UDP datagram arrived for a port with
                                     nothing bound to it. Expected to be
                                     non-zero on any real segment - scanners
                                     and stray broadcasts land here.        */
    ETH_NET_CNT_UDP_BAD_SUM     /**< A UDP datagram carried a checksum that
                                     did not verify. A climbing value with
                                     traffic otherwise healthy points at the
                                     pseudo-header, not the wire.           */
} Eth_Net_CounterType;

/* ====================================================================== */
/* Wire-format accessors                                                  */
/* ====================================================================== */

/**
 * \brief Read a 16-bit big-endian field from the wire.
 *
 * \param[in] p Address of the first (most significant) octet. Need not be
 *              aligned; the function reads octets, never a wider type.
 * \return The field value in host arithmetic order.
 *
 * \note This *is* the network-to-host conversion. Because the value is
 *       assembled by shifting octets, the result is correct on a big-endian
 *       and a little-endian host alike, with no byte swap and no compile-time
 *       endian test.
 */
static inline uint16_t Eth_Net_ReadBe16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/**
 * \brief Read a 32-bit big-endian field from the wire.
 *
 * \param[in] p Address of the first (most significant) octet, any alignment.
 * \return The field value in host arithmetic order.
 */
static inline uint32_t Eth_Net_ReadBe32(const uint8_t *p)
{
    return (((uint32_t)p[0] << 24) |
            ((uint32_t)p[1] << 16) |
            ((uint32_t)p[2] << 8)  |
             (uint32_t)p[3]);
}

/**
 * \brief Write a 16-bit field to the wire in big-endian order.
 *
 * \param[out] p     Address of the first octet to write, any alignment.
 * \param[in]  value Value in host arithmetic order.
 */
static inline void Eth_Net_WriteBe16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)((value >> 8) & 0xFFU);
    p[1] = (uint8_t)(value & 0xFFU);
}

/**
 * \brief Write a 32-bit field to the wire in big-endian order.
 *
 * \param[out] p     Address of the first octet to write, any alignment.
 * \param[in]  value Value in host arithmetic order.
 */
static inline void Eth_Net_WriteBe32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)((value >> 24) & 0xFFU);
    p[1] = (uint8_t)((value >> 16) & 0xFFU);
    p[2] = (uint8_t)((value >> 8) & 0xFFU);
    p[3] = (uint8_t)(value & 0xFFU);
}

/* ====================================================================== */
/* Public interface                                                       */
/* ====================================================================== */

/**
 * \brief The all-ones MAC address used as the Ethernet broadcast target.
 *
 * \details
 * Defined once in Eth_Net.c so that Rule 8.6 is satisfied and so that ARP
 * does not have to build a broadcast address on the stack every time it
 * sends a request.
 */
extern const Eth_MacAddrType Eth_Net_BroadcastMac;

/**
 * \brief Bind the protocol layer to a station identity.
 *
 * \details
 * Stores the addresses this station will answer for and clears the ARP
 * cache. Must be called after \ref Eth_Mac_SetMacAddress with the same MAC,
 * otherwise the MAC filters out frames this layer is waiting for, or - with
 * filtering off - this layer answers ARP with an address the MAC does not
 * accept, and the peer's next unicast frame is silently dropped by hardware.
 *
 * \param[in] mac Station MAC address. Copied; the caller may reuse storage.
 * \param[in] ip  Station IPv4 address in host order, e.g. ::ETH_CFG_IPV4_ADDR.
 *
 * \return Result of the request.
 * \retval ETH_OK      The layer is ready.
 * \retval ETH_E_PARAM \p mac was NULL, \p ip was zero, or \p mac was a group
 *                     address. A station may not own a multicast address.
 *
 * \post \ref Eth_Net_HandleFrame may be called.
 */
Eth_ReturnType Eth_Net_Init(const Eth_MacAddrType *mac, Eth_Ipv4AddrType ip);

/**
 * \brief Process one received frame.
 *
 * \details
 * Called by the main loop for every buffer \ref Eth_Mac_Receive delivers.
 * The frame is parsed in place - nothing is copied - and any reply is built
 * in a separate transmit buffer, so the received data stays valid for the
 * whole call.
 *
 * Ownership is not transferred. This function neither releases nor retains
 * \p frame; the caller must still call \ref Eth_Mac_ReleaseRxBuffer when it
 * returns, whatever it returns. Holding on to receive buffers starves the
 * DMA ring.
 *
 * \param[in] frame Buffer obtained from \ref Eth_Mac_Receive.
 *
 * \return What became of the frame.
 * \retval ETH_OK          Handled, or deliberately ignored because it was
 *                         not addressed to this station or carried an
 *                         EtherType this build does not implement. Neither
 *                         is an error.
 * \retval ETH_E_PARAM     \p frame was NULL, had no data, or was shorter
 *                         than an Ethernet header - it was malformed.
 * \retval ETH_E_STATE     \ref Eth_Net_Init has not run.
 * \retval ETH_E_NO_BUFFER A reply was owed but no transmit buffer was free.
 *                         The frame is still consumed; the peer will retry.
 */
Eth_ReturnType Eth_Net_HandleFrame(const Eth_BufferType *frame);

/**
 * \brief The station MAC address this layer answers for.
 * \return Pointer to internal storage, valid for the lifetime of the program.
 * \pre \ref Eth_Net_Init has succeeded; before that the address is all zeroes.
 */
const Eth_MacAddrType *Eth_Net_GetMacAddress(void);

/**
 * \brief The station IPv4 address this layer answers for.
 * \return The address in host order, or zero before \ref Eth_Net_Init.
 */
Eth_Ipv4AddrType Eth_Net_GetIpAddress(void);

/** \brief The station's subnet mask, host order. */
Eth_Ipv4AddrType Eth_Net_GetNetmask(void);

/** \brief The default gateway, host order; 0 when there is none. */
Eth_Ipv4AddrType Eth_Net_GetGateway(void);

/**
 * \brief Change the station's IPv4 configuration at run time.
 *
 * \param[in] ip      New address, or 0 to become unconfigured.
 * \param[in] mask    Subnet mask.
 * \param[in] gateway Default gateway, or 0 for none.
 * \return ETH_OK, or ETH_E_PARAM if \p gateway is set but off \p ip's subnet.
 *
 * \details
 * Used by the DHCP client, and by an application that wants to set the
 * address itself. ARP replies, ICMP replies, and every subsequent send use
 * the new values at once; connections that already exist keep their peer's
 * hardware address and continue unless the peer stops answering. The ARP
 * cache is kept: it maps addresses of other stations, which have not moved.
 */
Eth_ReturnType Eth_Net_SetAddress(Eth_Ipv4AddrType ip, Eth_Ipv4AddrType mask, Eth_Ipv4AddrType gateway);

/**
 * \brief Borrow a transmit buffer and write the Ethernet header into it.
 *
 * \details
 * On success the buffer is lent by the MAC driver and the 14-octet header is
 * already in place, so the caller writes its payload starting at
 * <tt>&buf->data[ETH_HDR_LEN]</tt> and has
 * <tt>buf->capacity - ETH_HDR_LEN</tt> octets to fill.
 *
 * \warning The MAC has no way to hand a lent transmit buffer back unsent: a
 *          buffer taken and not passed to \ref Eth_Net_SendFrame occupies a
 *          ring slot forever, and after a few of those the transmit path is
 *          dead. Therefore validate *everything* about the reply before
 *          calling this, and make the matching \ref Eth_Net_SendFrame
 *          unconditional. Every caller in this stack is written that way.
 *
 * \param[out] buf       Receives the lent buffer.
 * \param[in]  dst       Destination MAC address.
 * \param[in]  etherType EtherType in host order, e.g. ::ETH_ETHERTYPE_ARP.
 *
 * \return Result of the request.
 * \retval ETH_OK          Buffer lent and header written.
 * \retval ETH_E_PARAM     \p buf or \p dst was NULL.
 * \retval ETH_E_STATE     The MAC is not initialised.
 * \retval ETH_E_NO_BUFFER The transmit ring is full. Back-pressure, not a
 *                         fault.
 */
Eth_ReturnType Eth_Net_BeginFrame(Eth_BufferType *buf,
                                  const Eth_MacAddrType *dst,
                                  uint16_t etherType);

/**
 * \brief Transmit a frame started by \ref Eth_Net_BeginFrame.
 *
 * \details
 * Short frames are padded to the 60-octet minimum and the FCS is appended by
 * the MAC, so \p payloadLength is the true count of protocol octets written
 * after the Ethernet header and nothing more.
 *
 * \param[in,out] buf           The buffer from \ref Eth_Net_BeginFrame.
 *                              Cleared by the MAC on success.
 * \param[in]     payloadLength Octets written after the Ethernet header.
 *
 * \return Result of the request.
 * \retval ETH_OK         Queued for transmission.
 * \retval ETH_E_PARAM    \p buf was NULL or was not a lent buffer.
 * \retval ETH_E_TOO_LONG \p payloadLength did not fit. The frame is still
 *                        sent, truncated to what fits - see the note.
 *
 * \note Truncating rather than refusing looks wrong until you consider the
 *       alternative: refusing would leave the descriptor lent forever and
 *       permanently shrink the transmit ring, while a truncated datagram is
 *       simply discarded by the peer on a length or checksum mismatch. A
 *       corrupt frame is recoverable; a leaked descriptor is not. No caller
 *       in this stack can reach the case, because each computes its length
 *       against the capacity before it asks for the buffer.
 */
Eth_ReturnType Eth_Net_SendFrame(Eth_BufferType *buf, uint16_t payloadLength);

/**
 * \brief The internet checksum of RFC 1071.
 *
 * \details
 * One implementation serves both the IPv4 header checksum and the ICMP
 * message checksum, because they are the same algorithm over different
 * spans. It lives here, in the module both of them already depend on, rather
 * than in IPv4 - ICMP's checksum covers no IPv4 field, and borrowing it from
 * the IPv4 module would imply a relationship that does not exist.
 *
 * The algorithm is the one's-complement sum of the data taken as 16-bit
 * big-endian words, complemented at the end:
 *
 *  -# Accumulate every 16-bit word into a 32-bit total. A 32-bit accumulator
 *     cannot overflow here: the largest span is a 1500-octet datagram, that
 *     is 750 words of at most 0xFFFF, a total below 0x02F2_FA0A.
 *  -# If the length is odd, the final octet is treated as the *high* half of
 *     a word padded with a zero low octet. Padding the other way round would
 *     produce a different sum and every peer would reject the result.
 *  -# Fold the carries out of the top half back into the bottom half until
 *     the total fits in 16 bits. This is what makes it a one's-complement
 *     sum rather than an ordinary one: in one's-complement arithmetic a
 *     carry out of the most significant bit is added back at the least
 *     significant end. Two folds always suffice, but the loop costs nothing
 *     and does not depend on that argument being right.
 *  -# Complement.
 *
 * \param[in] data   First octet to sum. Any alignment.
 * \param[in] length Octets to sum.
 *
 * \return The checksum, ready to be placed on the wire with
 *         Eth_Net_WriteBe16().
 *
 * \note To *verify* a header, run this over the whole header with the
 *       checksum field left in place: a valid message sums to 0xFFFF, so
 *       the complemented result is exactly zero. Anything else is corrupt.
 *
 * \pre \p data is non-NULL. A NULL pointer returns 0xFFFF, which is not zero
 *      and therefore fails every verification - the safe direction to fail in.
 */
uint16_t Eth_Net_Checksum16(const uint8_t *data, uint16_t length);

/** \brief Octets in a transport pseudo-header: two addresses, zero, proto, length. */
#define ETH_NET_PSEUDO_LEN      (12U)

/**
 * \brief Ones-complement checksum over a transport pseudo-header and segment.
 *
 * \param[in] src      Source IPv4 address, host order.
 * \param[in] dst      Destination IPv4 address, host order.
 * \param[in] protocol IPv4 protocol number: 17 for UDP, 6 for TCP.
 * \param[in] segment  Transport header followed by its payload.
 * \param[in] length   Octets in \p segment, including its header.
 *
 * \return The value to store in the transport checksum field.
 *
 * \details
 * The pseudo-header is summed but never transmitted. It exists so that a
 * segment delivered to the wrong host, or under the wrong protocol number,
 * is detected - which a transport header alone cannot do, because it
 * carries no addresses.
 *
 * UDP and TCP differ here by exactly one byte, the protocol number, which is
 * why this is one function and not two. Two implementations of the same
 * arithmetic drift; this one is exercised against a hand-computed constant
 * by case 14 of Eth_Udp_SelfTest().
 *
 * \note UDP may transmit a zero checksum to mean "not computed". TCP may
 *       NOT - there is no such encoding for TCP, and a zero there is simply
 *       wrong. The rule belongs to the caller, not to this function.
 */
uint16_t Eth_Net_PseudoChecksum(Eth_Ipv4AddrType src,
                                Eth_Ipv4AddrType dst,
                                uint8_t          protocol,
                                const uint8_t   *segment,
                                uint16_t         length);


/* Eth_Net_ChecksumAccumulate() and Eth_Net_ChecksumFinish() used to be
 * declared here. They are static in Eth_Net.c now: the only thing that ever
 * needed a running sum across two regions was the transport pseudo-header,
 * and that moved into this module as Eth_Net_PseudoChecksum(). Un-static
 * them if a protocol outside this file ever needs a multi-region sum.
 */

/**
 * \brief Compare two MAC addresses.
 * \param[in] a First address.
 * \param[in] b Second address.
 * \return true when all six octets match. false if either pointer is NULL.
 */
bool Eth_Net_MacEqual(const Eth_MacAddrType *a, const Eth_MacAddrType *b);

/**
 * \brief Test for the all-ones broadcast address.
 * \param[in] a Address to test.
 * \return true when \p a is ff:ff:ff:ff:ff:ff. false if \p a is NULL.
 */
bool Eth_Net_MacIsBroadcast(const Eth_MacAddrType *a);

/**
 * \brief Test the I/G bit, which marks broadcast and multicast addresses.
 * \param[in] a Address to test.
 * \return true when \p a is a group address. false if \p a is NULL.
 */
bool Eth_Net_MacIsGroup(const Eth_MacAddrType *a);

/**
 * \brief Record one event in the protocol layer counters.
 *
 * \details
 * Used by the ARP, IPv4 and ICMP modules to report what they did with a
 * frame. Expands to nothing useful when ::ETH_CFG_ENABLE_STATS is zero, but
 * remains callable so that no call site needs a conditional around it.
 *
 * \param[in] which Counter to increment. An out-of-range value is ignored.
 */
void Eth_Net_Count(Eth_Net_CounterType which);

/**
 * \brief Read the protocol layer counters.
 * \return Pointer to the counter block. Never NULL, and never stale: it is
 *         the live block, not a copy.
 */
const Eth_Net_StatsType *Eth_Net_GetStats(void);

/**
 * \brief Periodic work for protocols that keep timers. Called by the facade.
 *
 * \param[in] linkUp The PHY link state as the facade last saw it.
 *
 * \details
 * Until TCP, nothing above the MAC needed time: ARP, IPv4, ICMP and UDP are
 * all pure functions of the segment in hand. TCP has connections that must
 * be reclaimed when the peer goes silent, and that needs a periodic call.
 * The facade makes it from the same timed branch that polls the PHY, every
 * ETH_CFG_LINK_POLL_MS, which is plenty for timeouts measured in seconds.
 */
void Eth_Net_MainFunction(bool linkUp);

/** \} */ /* end of eth_net */

#endif /* ETH_NET_H */
