/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Ipv4.h
 * \brief   IPv4 header parsing, header construction and protocol dispatch.
 *
 * \details
 * This module implements exactly as much of RFC 791 as a device that answers
 * ping needs, and deliberately no more. It parses and validates an incoming
 * header, rejects everything it cannot honestly handle, and builds a header
 * for a reply. It does not fragment, reassemble, route, or process options.
 *
 * \par What is deliberately missing, and why that is safe
 * - <b>Fragment reassembly.</b> A datagram with a non-zero fragment offset or
 *   the More Fragments flag set is dropped. Reassembly needs a buffer pool
 *   and a timer, both of which this stack refuses to have, and a half-hearted
 *   implementation of it is a classic source of remote memory-corruption
 *   bugs. Dropping is correct behaviour: the peer sees the echo request go
 *   unanswered exactly as if the datagram had been lost.
 * - <b>Options.</b> Headers longer than 20 octets are parsed - the IHL field
 *   is honoured when locating the payload, so an option-bearing datagram is
 *   still handled - but no option is interpreted. Ignoring options is what
 *   RFC 1122 requires of a host that does not implement them.
 * - <b>Forwarding.</b> Only datagrams addressed to this station's own address
 *   are accepted. A broadcast or multicast destination is dropped without a
 *   reply; see \ref Eth_Ipv4_HandleFrame for why that matters.
 *
 * \par Validation order
 * Fields are checked in the order that makes each subsequent read safe:
 * length before version, version before IHL, IHL before the payload bounds,
 * and the header checksum before anything is acted on. A parser that reads a
 * field it has not yet proved to exist is a parser with a remote read
 * primitive in it.
 */
#ifndef ETH_IPV4_H
#define ETH_IPV4_H

#include "Eth_Types.h"
#include "Eth_Net.h"

/**
 * \defgroup eth_ipv4 IPv4
 * \brief Minimal IPv4 host processing: parse, validate, build, dispatch.
 * \ingroup eth_net
 * \{
 */

/* ====================================================================== */
/* Header layout                                                          */
/* ====================================================================== */

/**
 * \defgroup eth_ipv4_off IPv4 header field offsets
 * \brief Octet offsets from the first octet of the IPv4 header.
 * \{
 */
#define ETH_IPV4_OFF_VER_IHL    (0U)    /**< Version:4, IHL:4.             */
#define ETH_IPV4_OFF_TOS        (1U)    /**< DSCP:6, ECN:2. Not used.      */
#define ETH_IPV4_OFF_TOTAL_LEN  (2U)    /**< Total length, 2 octets.       */
#define ETH_IPV4_OFF_ID         (4U)    /**< Identification, 2 octets.     */
#define ETH_IPV4_OFF_FLAGS_FRAG (6U)    /**< Flags:3, fragment offset:13.  */
#define ETH_IPV4_OFF_TTL        (8U)    /**< Time to live, 1 octet.        */
#define ETH_IPV4_OFF_PROTOCOL   (9U)    /**< Payload protocol, 1 octet.    */
#define ETH_IPV4_OFF_CHECKSUM   (10U)   /**< Header checksum, 2 octets.    */
#define ETH_IPV4_OFF_SRC        (12U)   /**< Source address, 4 octets.     */
#define ETH_IPV4_OFF_DST        (16U)   /**< Destination address, 4 octets.*/
/** \} */

/** Version number this module accepts. Anything else is not IPv4. */
#define ETH_IPV4_VERSION        (4U)

/** Smallest legal header: five 32-bit words, no options. */
#define ETH_IPV4_HDR_MIN_LEN    (20U)

/** Largest legal header: IHL is four bits, so 15 words. */
#define ETH_IPV4_HDR_MAX_LEN    (60U)

/** Smallest legal value of the IHL field, in 32-bit words. */
#define ETH_IPV4_IHL_MIN        (5U)

/** IHL counts 32-bit words; this converts it to octets. */
#define ETH_IPV4_IHL_UNIT       (4U)

/** Protocol number of ICMP, RFC 792. */
#define ETH_IPV4_PROTO_ICMP     (1U)

/** \brief Payload is UDP, RFC 768. */
#define ETH_IPV4_PROTO_UDP      (17U)

/** \brief Payload is TCP, RFC 9293. */
#define ETH_IPV4_PROTO_TCP      (6U)

/**
 * \brief Time to live written into datagrams this station originates.
 *
 * \details
 * 64 is the value RFC 1700 recommends and what every mainstream host uses.
 * It is a hop budget, not a time: too low and replies die inside a large
 * network, too high and a routing loop takes longer to break.
 */
#define ETH_IPV4_DEFAULT_TTL    (64U)

/** More Fragments flag, within the 16-bit flags-and-offset field. */
#define ETH_IPV4_FLAG_MF        (0x2000U)

/** Don't Fragment flag, within the 16-bit flags-and-offset field. */
#define ETH_IPV4_FLAG_DF        (0x4000U)

/** Fragment offset occupies the low 13 bits of the same field. */
#define ETH_IPV4_FRAG_OFF_MASK  (0x1FFFU)

/* ====================================================================== */
/* Types                                                                  */
/* ====================================================================== */

/**
 * \brief A parsed and validated IPv4 header.
 *
 * \details
 * Produced only by \ref Eth_Ipv4_ParseHeader, and only when every check
 * passed. A handler receiving one of these may use \c payload and
 * \c payloadLength without further bounds checking of its own - that is the
 * whole point of the structure. \c payloadLength is derived from the header's
 * own total-length field, not from the frame length, so Ethernet padding is
 * already excluded.
 */
typedef struct
{
    uint8_t          headerLength;  /**< Header size in octets, 20 to 60.  */
    uint8_t          ttl;           /**< Time to live as received.         */
    uint8_t          protocol;      /**< Payload protocol number.          */
    uint16_t         totalLength;   /**< Header plus payload, from the
                                         header's own field.               */
    uint16_t         identification;/**< Identification field as received. */
    Eth_Ipv4AddrType src;           /**< Source address, host order.       */
    Eth_Ipv4AddrType dst;           /**< Destination address, host order.  */
    const uint8_t   *payload;       /**< First octet after the header.     */
    uint16_t         payloadLength; /**< Real payload octets, padding
                                         excluded.                         */
} Eth_Ipv4_HeaderType;

/* ====================================================================== */
/* Public interface                                                       */
/* ====================================================================== */

/**
 * \brief Parse and validate an IPv4 header.
 *
 * \details
 * Rejects, in this order: a span too short to hold a minimum header, a
 * version other than 4, an IHL below 5 or larger than the span, a total
 * length that disagrees with the header size or overruns the span, a
 * fragment, and finally a header whose checksum does not verify. Only after
 * all of that is \p header written.
 *
 * A total length *shorter* than \p length is normal and accepted: the MAC
 * pads every frame to 60 octets, so a 28-octet ping datagram arrives with 18
 * octets of padding behind it. Trusting \p length instead of the total-length
 * field is how padding ends up echoed back to the peer.
 *
 * \param[in]  data   First octet of the IPv4 header.
 * \param[in]  length Octets available at \p data, padding included.
 * \param[out] header Written only on success.
 *
 * \return Result of the parse.
 * \retval ETH_OK      The header is well formed and \p header is filled in.
 * \retval ETH_E_PARAM \p data or \p header was NULL, or the header failed any
 *                     validity check. There is nothing the caller can do but
 *                     drop the datagram.
 */
Eth_ReturnType Eth_Ipv4_ParseHeader(const uint8_t *data,
                                    uint16_t length,
                                    Eth_Ipv4_HeaderType *header);

/**
 * \brief Build a 20-octet IPv4 header for an outgoing datagram.
 *
 * \details
 * Writes a header with no options, no fragmentation, the default TTL and a
 * correct checksum. The identification field comes from a counter that
 * increments on every call; since this station never fragments, the value
 * only has to be unique enough for a peer to tell two datagrams apart, and a
 * monotonic counter is the cheapest way to achieve that.
 *
 * The checksum is computed last, over the finished header with the checksum
 * field zeroed - the field must read as zero while it is being summed, or the
 * result includes a stale value and the peer discards the datagram.
 *
 * \param[out] data          Where the header goes.
 * \param[in]  capacity      Octets available at \p data.
 * \param[in]  src           Source address, host order.
 * \param[in]  dst           Destination address, host order.
 * \param[in]  protocol      Payload protocol number, e.g.
 *                           ::ETH_IPV4_PROTO_ICMP.
 * \param[in]  payloadLength Octets of payload that will follow the header.
 *
 * \return Octets written, which is always ::ETH_IPV4_HDR_MIN_LEN on success,
 *         or 0 when \p data was NULL, \p capacity was too small, or the
 *         resulting datagram would exceed ::ETH_PAYLOAD_MAX.
 */
uint16_t Eth_Ipv4_BuildHeader(uint8_t *data,
                              uint16_t capacity,
                              Eth_Ipv4AddrType src,
                              Eth_Ipv4AddrType dst,
                              uint8_t protocol,
                              uint16_t payloadLength);

/**
 * \brief Handle one frame whose EtherType is ::ETH_ETHERTYPE_IPV4.
 *
 * \details
 * Parses the header, checks the destination, and dispatches by protocol
 * number. Only ICMP is implemented; any other protocol is dropped in
 * silence. RFC 1122 would allow an ICMP protocol-unreachable reply, but
 * emitting one turns this device into a way of bouncing traffic at a third
 * party, and it is of no use to anyone during bring-up.
 *
 * Datagrams not addressed to this station's own unicast address are dropped,
 * including directed and limited broadcasts. That is a deliberate refusal to
 * be an amplifier: a single broadcast echo request that every host on a
 * segment answers is the classic smurf attack, and a device that answers
 * broadcast pings is the tool used to run one.
 *
 * \param[in] frame The validated Ethernet frame view.
 *
 * \return What became of the datagram.
 * \retval ETH_OK          Handled, or ignored for a documented reason.
 * \retval ETH_E_PARAM     \p frame was NULL or the header was malformed.
 * \retval ETH_E_NO_BUFFER A reply was owed but no transmit buffer was free.
 */
Eth_ReturnType Eth_Ipv4_HandleFrame(const Eth_Net_FrameType *frame);

/**
 * \brief Is \p dst a broadcast this station receives: the limited broadcast
 *        255.255.255.255, or the directed broadcast of its own subnet?
 */
bool Eth_Ipv4_IsBroadcastDst(Eth_Ipv4AddrType dst);

/**
 * \brief Where a datagram for \p dst is actually sent: \p dst itself when it is
 *        on the subnet or a broadcast, the gateway when it is not.
 *
 * \param[in]  dst     Destination address.
 * \param[out] nextHop The address to resolve with ARP, or the broadcast address.
 * \retval ETH_OK         \p nextHop is set.
 * \retval ETH_E_PARAM    \p dst is 0 or \p nextHop is NULL.
 * \retval ETH_E_NO_ROUTE Off the subnet and no gateway, or this station has no
 *                       address yet (only broadcasts leave an unconfigured station).
 *
 * \details
 * The whole routing table of this stack: one subnet and one default route.
 * A link-local prefix (169.254/16) is not treated as always on-link, as
 * RFC 3927 would have it; a mask is a mask here.
 */
Eth_ReturnType Eth_Ipv4_NextHop(Eth_Ipv4AddrType dst, Eth_Ipv4AddrType *nextHop);

/** \} */ /* end of eth_ipv4 */

#endif /* ETH_IPV4_H */
