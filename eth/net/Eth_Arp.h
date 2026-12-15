/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Arp.h
 * \brief   Address Resolution Protocol: answering requests, learning peers.
 *
 * \details
 * ARP is what makes the board reachable at all. Before a host can send a
 * single IPv4 datagram to this station it has to learn the MAC address that
 * owns the station's IPv4 address, and the only way it can do that is to
 * broadcast an ARP request and get an answer. A device that ignores ARP is
 * invisible: ping reports "destination host unreachable" and nothing ever
 * reaches the IPv4 code at all. That is why ARP, not ICMP, is the first
 * thing to get working and the first thing to suspect when it does not.
 *
 * The implementation follows RFC 826 with the packet format fixed to
 * Ethernet hardware and IPv4 protocol addresses - the only combination this
 * stack can encounter - and adds the small cache RFC 826 describes.
 *
 * \par Cache semantics
 * RFC 826 specifies a two-step update that is easy to get subtly wrong, so it
 * is worth stating: the sender's address pair is merged into the cache
 * whenever an entry for that protocol address <em>already exists</em>,
 * whatever the packet was for; a <em>new</em> entry is created only when the
 * packet was addressed to this station. The effect is that a station learns
 * from the conversations it takes part in, and updates - but does not
 * accumulate - entries for everyone else's. Without the second half of the
 * rule, one busy segment fills a four-entry cache with strangers in
 * milliseconds.
 *
 * \par Trust
 * ARP has no authentication whatsoever; anything on the segment can claim
 * any address. The cache here is therefore treated as a hint for outgoing
 * traffic, never as an authorisation for anything. Two specific abuses are
 * refused: a packet whose sender hardware address is a group address, which
 * no real station has and which would poison every peer that believed it,
 * and a packet claiming this station's own IPv4 address, which is either a
 * misconfiguration or an attempt to hijack the address.
 *
 * \note The whole module compiles away when ::ETH_CFG_ENABLE_ARP is zero.
 *       The declarations disappear with it, so a call left behind is a
 *       compile error at the call site rather than an obscure link failure.
 */
#ifndef ETH_ARP_H
#define ETH_ARP_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"
#include "Eth_Net.h"

#if (ETH_CFG_ENABLE_ARP != 0)

/**
 * \defgroup eth_arp ARP
 * \brief Address resolution: request handling, reply generation, cache.
 * \ingroup eth_net
 * \{
 */

/* ====================================================================== */
/* Packet layout                                                          */
/* ====================================================================== */

/**
 * \defgroup eth_arp_off ARP packet field offsets
 * \brief Octet offsets from the first octet of the ARP payload, for the
 *        Ethernet-over-IPv4 binding this stack uses.
 * \{
 */
#define ETH_ARP_OFF_HTYPE       (0U)    /**< Hardware type, 2 octets.      */
#define ETH_ARP_OFF_PTYPE       (2U)    /**< Protocol type, 2 octets.      */
#define ETH_ARP_OFF_HLEN        (4U)    /**< Hardware address size.        */
#define ETH_ARP_OFF_PLEN        (5U)    /**< Protocol address size.        */
#define ETH_ARP_OFF_OPER        (6U)    /**< Operation, 2 octets.          */
#define ETH_ARP_OFF_SHA         (8U)    /**< Sender hardware address.      */
#define ETH_ARP_OFF_SPA         (14U)   /**< Sender protocol address.      */
#define ETH_ARP_OFF_THA         (18U)   /**< Target hardware address.      */
#define ETH_ARP_OFF_TPA         (24U)   /**< Target protocol address.      */
/** \} */

/** Octets in an ARP packet for Ethernet and IPv4: 8 fixed + 2*(6+4). */
#define ETH_ARP_PACKET_LEN      (28U)

/** Protocol address size this binding carries: an IPv4 address is 4 octets. */
#define ETH_ARP_PLEN_IPV4       (4U)

/** Hardware type 1 is Ethernet. */
#define ETH_ARP_HTYPE_ETHERNET  (0x0001U)

/** Operation 1: "who has this protocol address?" */
#define ETH_ARP_OPER_REQUEST    (0x0001U)

/** Operation 2: "I do, and here is my hardware address." */
#define ETH_ARP_OPER_REPLY      (0x0002U)

/* ====================================================================== */
/* Public interface                                                       */
/* ====================================================================== */

/**
 * \brief Empty the ARP cache.
 *
 * \details
 * Called from \ref Eth_Net_Init. Also worth calling if the station's IPv4
 * address is ever changed, because every cached peer learned the old one.
 *
 * \post \ref Eth_Arp_Lookup fails for every address.
 */
void Eth_Arp_Init(void);

/**
 * \brief Handle one frame whose EtherType is ::ETH_ETHERTYPE_ARP.
 *
 * \details
 * Validates the packet, updates the cache according to the RFC 826 rule
 * described in the file header, and - if this was a request for this
 * station's address - sends a reply.
 *
 * The reply is unicast back to the requester rather than broadcast. Both are
 * legal; unicast is what every mainstream implementation does, and it keeps
 * the reply off the other ports of a switch.
 *
 * \param[in] frame The validated Ethernet frame view.
 *
 * \return What became of the packet.
 * \retval ETH_OK          Handled, or ignored because it was not for this
 *                         station.
 * \retval ETH_E_PARAM     \p frame was NULL, the payload was shorter than
 *                         ::ETH_ARP_PACKET_LEN, or a fixed field held a
 *                         value this binding cannot carry.
 * \retval ETH_E_NO_BUFFER A reply was owed but no transmit buffer was free.
 */
Eth_ReturnType Eth_Arp_HandleFrame(const Eth_Net_FrameType *frame);

/**
 * \brief Broadcast a request for the MAC address that owns an IPv4 address.
 *
 * \details
 * Not needed to answer a ping - a peer that pings this station has already
 * resolved it - but it is what makes the cache useful for anything this
 * station originates, and it is the only way to test the transmit path
 * without waiting for someone else to talk first.
 *
 * \param[in] target Address to resolve, host order.
 *
 * \return Result of the request.
 * \retval ETH_OK          The request was queued for transmission.
 * \retval ETH_E_PARAM     \p target was zero or was this station's own
 *                         address.
 * \retval ETH_E_STATE     \ref Eth_Net_Init has not run.
 * \retval ETH_E_NO_BUFFER No transmit buffer was free.
 */
Eth_ReturnType Eth_Arp_SendRequest(Eth_Ipv4AddrType target);

/**
 * \brief Announce this station's address: an ARP request whose sender and
 *        target are both ourselves (RFC 5227 section 2.3).
 *
 * \details
 * Sent when an address is applied, by DHCP or as the fallback. Every
 * station on the segment updates its neighbour cache from it, which is what
 * lets a host with several link-local interfaces find a freshly configured
 * board on the right one instead of probing the others first.
 *
 * \retval ETH_OK          Queued.
 * \retval ETH_E_STATE     No address to announce.
 * \retval ETH_E_NO_BUFFER No transmit buffer was free.
 */
Eth_ReturnType Eth_Arp_Announce(void);

/**
 * \brief Look up a cached hardware address.
 *
 * \param[in]  ip  Protocol address to resolve, host order.
 * \param[out] mac Written only on success.
 *
 * \return Result of the lookup.
 * \retval ETH_OK        Found; \p mac is filled in.
 * \retval ETH_E_PARAM   \p mac was NULL or \p ip was zero.
 * \retval ETH_E_NO_DATA Not cached. The caller should send a request with
 *                       \ref Eth_Arp_SendRequest and try again later.
 */
Eth_ReturnType Eth_Arp_Lookup(Eth_Ipv4AddrType ip, Eth_MacAddrType *mac);

/** \} */ /* end of eth_arp */

#endif /* ETH_CFG_ENABLE_ARP */

#endif /* ETH_ARP_H */
