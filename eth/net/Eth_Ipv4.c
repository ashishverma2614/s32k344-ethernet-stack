/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Ipv4.c
 * \brief   Implementation of IPv4 header validation, construction and
 *          protocol dispatch.
 *
 * \details
 * The parser is the security boundary of this stack. Everything above it is
 * written as though its inputs are sane, which is only true because nothing
 * gets past this file until it has been proved sane. Two properties are
 * maintained without exception:
 *
 *  - no field is read before the length that guarantees its presence has
 *    been checked;
 *  - no length used later is taken from anywhere but the header, and every
 *    such length is checked against the octets the MAC actually delivered.
 *
 * The second point is the one that catches people out. The header's total
 * length field is attacker-controlled: a 60-octet frame can claim to carry
 * a 1500-octet datagram. If that claim is believed, the ICMP module copies
 * 1480 octets out of a 1536-octet DMA buffer and sends whatever followed the
 * frame - the previous frame, most likely - to the peer that asked. So the
 * total length is checked against the received length before it is used, and
 * used in preference to it afterwards.
 */

#include "Eth_Ipv4.h"

#include "Eth_Types.h"
#include "Eth_Cfg.h"
#include "Eth_Net.h"

#if (ETH_CFG_ENABLE_ICMP != 0)
#include "Eth_Icmp.h"
#endif

/* Its own guard, and not folded in with ICMP's above. Sharing one guard
 * built fine in the default configuration, where both are enabled, and
 * broke the moment ICMP was switched off on its own: the dispatch call to
 * Eth_Udp_HandleDatagram is guarded on ETH_CFG_ENABLE_UDP, so it survived
 * while its declaration did not. */
#if (ETH_CFG_ENABLE_UDP != 0)
#include "Eth_Udp.h"
#endif

#if (ETH_CFG_ENABLE_TCP != 0)
#include "Eth_Tcp.h"
#endif

/**
 * \addtogroup eth_ipv4
 * \{
 */

/* ====================================================================== */
/* Internal constants and state                                           */
/* ====================================================================== */

/** The version field occupies the high nibble of the first header octet. */
#define ETH_IPV4_VER_SHIFT      (4U)

/** The IHL field occupies the low nibble of the first header octet. */
#define ETH_IPV4_IHL_MASK       (0x0FU)

/** Differentiated services and ECN: this station requests nothing special. */
#define ETH_IPV4_TOS_DEFAULT    (0x00U)

/**
 * \brief Identification counter for datagrams this station originates.
 *
 * \details
 * RFC 791 only requires the identification to be unique among the datagrams
 * in flight between one address pair for one protocol, and its sole purpose
 * is reassembly of fragments. This station never fragments, so a plain
 * incrementing counter is not merely adequate, it is exactly as good as
 * anything more elaborate would be. It is deliberately not reset by
 * \ref Eth_Ipv4_BuildHeader's callers, so that a restart of the protocol
 * layer does not repeat identifiers a peer may still be holding.
 */
static uint16_t Eth_Ipv4Id = 0U;

/* ====================================================================== */
/* Public interface                                                       */
/**
 * \brief Is \p addr an address no legitimate datagram can come FROM?
 *
 * \param[in] addr Source address from a received header, host order.
 *
 * \details
 * RFC 1122 3.2.1.3 requires a host to silently discard a datagram whose
 * source is a broadcast or multicast address. Nothing can legitimately send
 * from one - they name a set of receivers, not a sender - so a datagram
 * claiming one is either broken or forged.
 *
 * The consequence of not checking is concrete and this stack had it. A
 * unicast frame carrying source 169.254.255.255 reached the UDP echo
 * service, which replied to the address it was asked to; Eth_Udp_Send()
 * correctly recognised that address as a broadcast and sent the reply to
 * ff:ff:ff:ff:ff:ff. One forged unicast datagram therefore produced a
 * broadcast on the segment - a packet amplifier, built out of two pieces of
 * code that were each behaving exactly as specified.
 *
 * Multicast is caught by the leading nibble: 224.0.0.0/4 is 1110 in the top
 * four bits, which also covers 240.0.0.0/4 reserved space above it.
 */
static bool Eth_Ipv4_SourceIsImpossible(Eth_Ipv4AddrType addr)
{
    Eth_Ipv4AddrType hostBits = ~Eth_Net_GetNetmask();
    bool             bad      = false;

    if (addr == 0xFFFFFFFFUL)
    {
        /* Limited broadcast. */
        bad = true;
    }
    else if ((addr & 0xE0000000UL) == 0xE0000000UL)
    {
        /* Multicast and the reserved range above it. */
        bad = true;
    }
    else if ((addr & hostBits) == hostBits)
    {
        /* Directed broadcast for some subnet. Tested against the host bits
         * of OUR mask, which is the only mask this station knows; a
         * directed broadcast for a foreign subnet with a different prefix
         * length is indistinguishable from an ordinary address here, and
         * cannot be caught without routing knowledge this stack does not
         * have. */
        bad = true;
    }
    else
    {
        /* Ordinary unicast source. */
    }

    return bad;
}

/* ====================================================================== */

/* Analysis suggests internal linkage: today only this file parses a header.
 * It is declared in Eth_Ipv4.h because it is the one validated entry point any
 * new upper-layer protocol must use to obtain a trustworthy header, and every
 * bounds check in the layer depends on that. Accepted deviation from MISRA
 * C:2012 Rule 8.7. */
/* cppcheck-suppress staticFunction */
Eth_ReturnType Eth_Ipv4_ParseHeader(const uint8_t *data,
                                    uint16_t length,
                                    Eth_Ipv4_HeaderType *header)
{
    Eth_ReturnType ret;
    uint8_t verIhl;
    uint8_t version;
    uint8_t ihl;
    uint16_t hdrLen;
    uint16_t totalLen;
    uint16_t flagsFrag;

    if ((data == NULL) || (header == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else if (length < (uint16_t)ETH_IPV4_HDR_MIN_LEN)
    {
        /* Below 20 octets not even the fixed part of the header is present,
         * so none of the reads below would be in bounds. */
        ret = ETH_E_PARAM;
    }
    else
    {
        verIhl    = data[ETH_IPV4_OFF_VER_IHL];
        version   = (uint8_t)(verIhl >> ETH_IPV4_VER_SHIFT);
        ihl       = (uint8_t)(verIhl & (uint8_t)ETH_IPV4_IHL_MASK);
        hdrLen    = (uint16_t)((uint16_t)ihl * (uint16_t)ETH_IPV4_IHL_UNIT);
        totalLen  = Eth_Net_ReadBe16(&data[ETH_IPV4_OFF_TOTAL_LEN]);
        flagsFrag = Eth_Net_ReadBe16(&data[ETH_IPV4_OFF_FLAGS_FRAG]);

        if (version != (uint8_t)ETH_IPV4_VERSION)
        {
            ret = ETH_E_PARAM;
        }
        else if (ihl < (uint8_t)ETH_IPV4_IHL_MIN)
        {
            /* An IHL below 5 would place the payload inside the header. It
             * is the classic way to make a naive parser compute a negative
             * payload length and then copy 65000 octets. */
            ret = ETH_E_PARAM;
        }
        else if (hdrLen > length)
        {
            /* The options the header claims to carry are not all here. */
            ret = ETH_E_PARAM;
        }
        else if ((totalLen < hdrLen) || (totalLen > length))
        {
            /* Too small to contain its own header, or claiming more octets
             * than the MAC delivered. Either way the payload bounds derived
             * from it would be wrong. */
            ret = ETH_E_PARAM;
        }
        else if ((flagsFrag &
                  ((uint16_t)ETH_IPV4_FLAG_MF |
                   (uint16_t)ETH_IPV4_FRAG_OFF_MASK)) != 0U)
        {
            /* A fragment. Reassembly is out of scope, and answering a
             * fragment as though it were whole would return a reply built
             * from a piece of a message. */
            ret = ETH_E_PARAM;
        }
        else if (Eth_Net_Checksum16(data, hdrLen) != 0U)
        {
            /* Summing a valid header including its stored checksum yields
             * 0xFFFF, so the complemented result is zero. Anything else
             * means at least one octet of the header is wrong, and none of
             * it can be trusted - not even the addresses a reply would use. */
            ret = ETH_E_PARAM;
        }
        else
        {
            header->headerLength   = (uint8_t)hdrLen;
            header->ttl            = data[ETH_IPV4_OFF_TTL];
            header->protocol       = data[ETH_IPV4_OFF_PROTOCOL];
            header->totalLength    = totalLen;
            header->identification = Eth_Net_ReadBe16(&data[ETH_IPV4_OFF_ID]);
            header->src            = Eth_Net_ReadBe32(&data[ETH_IPV4_OFF_SRC]);
            header->dst            = Eth_Net_ReadBe32(&data[ETH_IPV4_OFF_DST]);
            header->payload        = &data[hdrLen];
            /* From the header's own total length, never from the frame
             * length: the difference is the Ethernet padding. */
            header->payloadLength  = (uint16_t)(totalLen - hdrLen);

            ret = ETH_OK;
        }
    }

    return ret;
}

uint16_t Eth_Ipv4_BuildHeader(uint8_t *data,
                              uint16_t capacity,
                              Eth_Ipv4AddrType src,
                              Eth_Ipv4AddrType dst,
                              uint8_t protocol,
                              uint16_t payloadLength)
{
    uint16_t written = 0U;
    uint32_t total = (uint32_t)payloadLength + (uint32_t)ETH_IPV4_HDR_MIN_LEN;
    uint16_t sum;

    if (data == NULL)
    {
        written = 0U;
    }
    else if (capacity < (uint16_t)ETH_IPV4_HDR_MIN_LEN)
    {
        written = 0U;
    }
    else if (total > (uint32_t)ETH_PAYLOAD_MAX)
    {
        /* Would not fit an Ethernet frame, and this station does not
         * fragment. Refusing here keeps the decision in one place. */
        written = 0U;
    }
    else
    {
        /* Version 4, IHL 5: no options, so the header is exactly 20 octets
         * and every offset below is a fixed constant. */
        data[ETH_IPV4_OFF_VER_IHL] =
            (uint8_t)(((uint8_t)ETH_IPV4_VERSION << ETH_IPV4_VER_SHIFT) |
                      (uint8_t)ETH_IPV4_IHL_MIN);
        data[ETH_IPV4_OFF_TOS] = (uint8_t)ETH_IPV4_TOS_DEFAULT;

        Eth_Net_WriteBe16(&data[ETH_IPV4_OFF_TOTAL_LEN], (uint16_t)total);
        Eth_Net_WriteBe16(&data[ETH_IPV4_OFF_ID], Eth_Ipv4Id);
        Eth_Ipv4Id++;

        /* Flags and fragment offset both zero. Don't Fragment is left clear
         * on purpose: it only has meaning for a datagram large enough that
         * some router might want to split it, and nothing this station sends
         * exceeds the minimum MTU every IPv4 path must support. */
        Eth_Net_WriteBe16(&data[ETH_IPV4_OFF_FLAGS_FRAG], 0U);

        data[ETH_IPV4_OFF_TTL]      = (uint8_t)ETH_IPV4_DEFAULT_TTL;
        data[ETH_IPV4_OFF_PROTOCOL] = protocol;

        /* The checksum field must read as zero while the header is summed;
         * leaving a previous value in place would fold it into the result
         * and every peer would discard the datagram. */
        Eth_Net_WriteBe16(&data[ETH_IPV4_OFF_CHECKSUM], 0U);

        Eth_Net_WriteBe32(&data[ETH_IPV4_OFF_SRC], src);
        Eth_Net_WriteBe32(&data[ETH_IPV4_OFF_DST], dst);

        sum = Eth_Net_Checksum16(data, (uint16_t)ETH_IPV4_HDR_MIN_LEN);
        Eth_Net_WriteBe16(&data[ETH_IPV4_OFF_CHECKSUM], sum);

        written = (uint16_t)ETH_IPV4_HDR_MIN_LEN;
    }

    return written;
}

bool Eth_Ipv4_IsBroadcastDst(Eth_Ipv4AddrType dst)
{
    Eth_Ipv4AddrType self = Eth_Net_GetIpAddress();
    Eth_Ipv4AddrType mask = Eth_Net_GetNetmask();
    bool             result;

    if (dst == 0xFFFFFFFFUL)
    {
        result = true;
    }
    else if ((self != 0UL) && (mask != 0xFFFFFFFFUL) && (dst == (self | ~mask)))
    {
        /* Every host bit set, on our subnet. Checked against our own
         * network so that an address on another subnet ending in 255 is
         * the ordinary unicast it is. */
        result = true;
    }
    else
    {
        result = false;
    }

    return result;
}

Eth_ReturnType Eth_Ipv4_NextHop(Eth_Ipv4AddrType dst, Eth_Ipv4AddrType *nextHop)
{
    Eth_ReturnType   ret;
    Eth_Ipv4AddrType self    = Eth_Net_GetIpAddress();
    Eth_Ipv4AddrType mask    = Eth_Net_GetNetmask();
    Eth_Ipv4AddrType gateway = Eth_Net_GetGateway();

    if ((dst == 0UL) || (nextHop == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_Ipv4_IsBroadcastDst(dst))
    {
        *nextHop = dst;
        ret = ETH_OK;
    }
    else if (self == 0UL)
    {
        /* Unconfigured: there is no subnet to be on. */
        ret = ETH_E_NO_ROUTE;
    }
    else if ((dst & mask) == (self & mask))
    {
        *nextHop = dst;
        ret = ETH_OK;
    }
    else if (gateway != 0UL)
    {
        *nextHop = gateway;
        ret = ETH_OK;
    }
    else
    {
        /* Off-subnet, and nobody to hand it to. ARPing for it would be
         * worse than useless - no host on this segment owns that address,
         * so the request goes unanswered and the caller waits for a
         * resolution that cannot happen. */
        ret = ETH_E_NO_ROUTE;
    }

    return ret;
}

Eth_ReturnType Eth_Ipv4_HandleFrame(const Eth_Net_FrameType *frame)
{
    Eth_ReturnType ret;
    Eth_Ipv4_HeaderType header;

    if (frame == NULL)
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        ret = Eth_Ipv4_ParseHeader(frame->payload,
                                   frame->payloadLength,
                                   &header);

        if (ret != ETH_OK)
        {
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
        }
        else if (Eth_Ipv4_SourceIsImpossible(header.src))
        {
            /* Checked BEFORE the destination test, so that it applies to
             * every datagram and not only to the ones addressed to us. */
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_E_PARAM;
        }
        else if ((header.dst != Eth_Net_GetIpAddress()) && !Eth_Ipv4_IsBroadcastDst(header.dst))
        {
            /* Not addressed to this station. Multicast destinations land
             * here too and are dropped without a reply. */
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_OK;
        }
        else if (Eth_Ipv4_IsBroadcastDst(header.dst) && (header.protocol != (uint8_t)ETH_IPV4_PROTO_UDP))
        {
            /* A broadcast is delivered to UDP only, and only to a port that
             * asked for broadcasts (DHCP does). Never to ICMP: a device that
             * answers a broadcast echo request is an amplifier, and one
             * broadcast packet then produces a reply from every host on the
             * segment. Never to TCP, which has no broadcast semantics. */
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_OK;
        }
        else
        {
            Eth_Net_Count(ETH_NET_CNT_IPV4);

#if (ETH_CFG_ENABLE_ICMP != 0)
            if (header.protocol == (uint8_t)ETH_IPV4_PROTO_ICMP)
            {
                ret = Eth_Icmp_HandleDatagram(frame, &header);
            }
            else
#endif
#if (ETH_CFG_ENABLE_UDP != 0)
            if (header.protocol == (uint8_t)ETH_IPV4_PROTO_UDP)
            {
                ret = Eth_Udp_HandleDatagram(frame, &header);
            }
            else
#endif
#if (ETH_CFG_ENABLE_TCP != 0)
            if (header.protocol == (uint8_t)ETH_IPV4_PROTO_TCP)
            {
                ret = Eth_Tcp_HandleSegment(frame, &header);
            }
            else
#endif
            {
                /* No transport is implemented. Silence is the correct
                 * response: an ICMP protocol-unreachable would let anyone
                 * use this station to send traffic to a forged source. */
                Eth_Net_Count(ETH_NET_CNT_DROPPED);
                ret = ETH_OK;
            }
        }
    }

    return ret;
}

/** \} */ /* end of eth_ipv4 */
