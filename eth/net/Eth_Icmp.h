/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Icmp.h
 * \brief   ICMP echo: turning a ping request into a ping reply.
 *
 * \details
 * This module implements one message pair from RFC 792 - echo request and
 * echo reply - because that pair is the acceptance test for the entire
 * stack. A successful ping proves the pad configuration, the RMII clocking,
 * the PHY link, the MAC descriptor rings and both directions of DMA, the
 * receive filter, ARP, the IPv4 parser, the checksum and the transmit path,
 * all in one round trip that any host can generate with a command that has
 * existed since 1983. Nothing else gives that much coverage for that little
 * code.
 *
 * No other ICMP type is implemented and none is generated. In particular
 * this station never emits destination-unreachable or time-exceeded
 * messages: they would be error reports about traffic it was not asked to
 * carry, and generating them lets a third party use the board to bounce
 * packets at someone else.
 *
 * \par The reply is a fresh frame, not the received one edited in place
 * The received frame lives in a DMA buffer that must be handed straight back
 * to the receive ring; holding it while it is edited and transmitted would
 * cost a receive descriptor and require the buffer to be lent to two engines
 * at once. So the reply is built in a transmit buffer and the echo data is
 * copied across. The copy is bounded by the transmit buffer's capacity, not
 * by the received length - the received length is attacker-controlled and
 * the capacity is not.
 *
 * \note The whole module compiles away when ::ETH_CFG_ENABLE_ICMP is zero.
 */
#ifndef ETH_ICMP_H
#define ETH_ICMP_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"
#include "Eth_Net.h"
#include "Eth_Ipv4.h"

#if (ETH_CFG_ENABLE_ICMP != 0)

/**
 * \defgroup eth_icmp ICMP
 * \brief Echo request handling, the acceptance test for the whole stack.
 * \ingroup eth_net
 * \{
 */

/* ====================================================================== */
/* Message layout                                                         */
/* ====================================================================== */

/**
 * \defgroup eth_icmp_off ICMP echo message field offsets
 * \brief Octet offsets from the first octet of the ICMP message.
 * \{
 */
#define ETH_ICMP_OFF_TYPE       (0U)    /**< Message type, 1 octet.        */
#define ETH_ICMP_OFF_CODE       (1U)    /**< Message code, 1 octet.        */
#define ETH_ICMP_OFF_CHECKSUM   (2U)    /**< Checksum, 2 octets.           */
#define ETH_ICMP_OFF_ID         (4U)    /**< Echo identifier, 2 octets.    */
#define ETH_ICMP_OFF_SEQ        (6U)    /**< Echo sequence, 2 octets.      */
#define ETH_ICMP_OFF_DATA       (8U)    /**< First octet of echo data.     */
/** \} */

/** Octets in an ICMP echo header, before the echo data. */
#define ETH_ICMP_HDR_LEN        (8U)

/** Type 8: echo request. */
#define ETH_ICMP_TYPE_ECHO_REQ  (8U)

/** Type 0: echo reply. */
#define ETH_ICMP_TYPE_ECHO_REP  (0U)

/** The only code defined for either echo message. */
#define ETH_ICMP_CODE_ECHO      (0U)

/**
 * \brief Largest ICMP message this station will build.
 *
 * \details
 * One maximum Ethernet payload less the IPv4 header. A larger reply cannot
 * be sent without fragmenting, which this stack does not do, so a request
 * bigger than this is dropped rather than answered with a truncated reply.
 */
#define ETH_ICMP_MSG_MAX        (ETH_PAYLOAD_MAX - ETH_IPV4_HDR_MIN_LEN)

/* ====================================================================== */
/* Public interface                                                       */
/* ====================================================================== */

/**
 * \brief Handle an IPv4 datagram whose protocol is ::ETH_IPV4_PROTO_ICMP.
 *
 * \details
 * Validates the message, and answers an echo request with an echo reply
 * carrying the same identifier, sequence number and data. Any other ICMP
 * type is ignored.
 *
 * The reply's checksum is recomputed from scratch rather than patched
 * incrementally. RFC 1624 shows how to adjust an existing checksum for the
 * two octets that change - type 8 becomes type 0, so the sum changes by a
 * known constant - and it would save a few hundred additions. It is not
 * worth it here: the incremental form has an end-around-carry edge case that
 * produces 0xFFFF where 0x0000 was required, that edge case is rare enough
 * to survive testing and be found in the field, and a full recompute of a
 * 1480-octet message is under a thousand cycles on a 160 MHz core that has
 * nothing else to do. Clarity wins where the cost is invisible.
 *
 * \param[in] frame The validated Ethernet frame view, needed for the peer's
 *                  MAC address so the reply can be unicast back without an
 *                  ARP lookup - the requester's address is right there in
 *                  the frame that just arrived.
 * \param[in] ip    The parsed IPv4 header, whose payload fields bound the
 *                  ICMP message.
 *
 * \return What became of the message.
 * \retval ETH_OK          Answered, or ignored for a documented reason.
 * \retval ETH_E_PARAM     A pointer was NULL, the message was shorter than
 *                         ::ETH_ICMP_HDR_LEN, or its checksum failed.
 * \retval ETH_E_TOO_LONG  The request was larger than ::ETH_ICMP_MSG_MAX and
 *                         a reply could not be built without fragmenting.
 * \retval ETH_E_NO_BUFFER No transmit buffer was free.
 */
Eth_ReturnType Eth_Icmp_HandleDatagram(const Eth_Net_FrameType *frame,
                                       const Eth_Ipv4_HeaderType *ip);

/** \} */ /* end of eth_icmp */

#endif /* ETH_CFG_ENABLE_ICMP */

#endif /* ETH_ICMP_H */
