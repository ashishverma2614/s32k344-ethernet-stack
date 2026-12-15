/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Net.c
 * \brief   Implementation of the protocol layer: receive filter, EtherType
 *          dispatch, transmit helpers and the internet checksum.
 *
 * \details
 * The receive path here is short on purpose. Everything it does before
 * handing a frame to a protocol module is a filter, and every filter exists
 * to make the next stage's assumptions true:
 *
 *  - the buffer exists and is at least a header long, so the header may be
 *    read at all;
 *  - the frame is addressed to this station or to everyone, so a promiscuous
 *    or mis-programmed MAC filter does not turn into protocol work on
 *    somebody else's traffic;
 *  - the EtherType is one this build implements.
 *
 * Only then does a handler see the frame, and by then it can read its own
 * header without asking whether the octets are there.
 *
 * \par Receive filtering in software as well as hardware
 * The MAC has a perfect-match filter and it is programmed with this
 * station's address, so in a correct system the destination check below
 * never rejects anything. It is still worth its four instructions: the MAC
 * may be in promiscuous mode for debugging, the filter may be misprogrammed,
 * and a stack that only works when the hardware filter is right is a stack
 * that hides the bug instead of showing it.
 */

#include "Eth_Net.h"
#include "Eth_Types.h"
#include "Eth_Cfg.h"
#include "Eth_Mac_Eqos.h"
#include "Eth_Arp.h"
#include "Eth_Udp.h"
#include "Eth_Tcp.h"
#include "Eth_Dhcp.h"
#include "Eth_Ipv4.h"

/**
 * \addtogroup eth_net
 * \{
 */

/* ====================================================================== */
/* Compile-time checks                                                    */
/* ====================================================================== */

/**
 * The transmit buffers the MAC lends are ::ETH_FRAME_MAX octets, which must
 * hold an Ethernet header plus at least a minimum-size payload - every
 * fixed-size packet this layer builds, an ARP packet being the largest of
 * them at 28 octets, fits inside that. If this ever fails, the runtime
 * capacity checks below start refusing replies instead of sending them, and
 * nothing answers a ping.
 */
ETH_STATIC_ASSERT(ETH_FRAME_MAX >= (ETH_HDR_LEN + ETH_PAYLOAD_MIN),
                  net_tx_room);

/* ====================================================================== */
/* Module state                                                           */
/* ====================================================================== */

/** Station MAC address, as told to \ref Eth_Net_Init. */
static Eth_MacAddrType Eth_NetMac;

/** Station IPv4 address in host order, as told to \ref Eth_Net_Init. */
static Eth_Ipv4AddrType Eth_NetIp;
/** \brief Subnet mask and default gateway, alongside the address. */
static Eth_Ipv4AddrType Eth_NetMask;
static Eth_Ipv4AddrType Eth_NetGateway;

/** False until \ref Eth_Net_Init succeeds; guards every entry point. */
static bool Eth_NetReady = false;

/** Counter block. Always present so \ref Eth_Net_GetStats cannot fail. */
static Eth_Net_StatsType Eth_NetStats;

/**
 * \brief The Ethernet broadcast address.
 * \details Defined here, once, so Rule 8.6 holds and no caller builds it.
 */
const Eth_MacAddrType Eth_Net_BroadcastMac =
{
    { 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU }
};

/**
 * \brief Increment a counter, or expand to nothing.
 *
 * \details
 * MISRA deviation: Directive 4.9 (function-like macro). A function cannot
 * name a structure member, and the alternative - an enumeration plus an
 * array of counters - trades a readable field name for an index and gains
 * nothing. The macro is single-statement safe through do/while(false).
 */
#if (ETH_CFG_ENABLE_STATS != 0)
#define ETH_NET_STAT_INC(field)     do { (Eth_NetStats.field)++; } while (false)
#else
#define ETH_NET_STAT_INC(field)     do { } while (false)
#endif

/* ====================================================================== */
/* Internal helpers                                                       */
/* ====================================================================== */

/**
 * \brief Fill in the parsed view of a frame whose header is known to exist.
 *
 * \param[in]  frame Received buffer, at least ::ETH_HDR_LEN octets long.
 * \param[out] view  Receives the parsed header and payload bounds.
 *
 * \details
 * The two addresses are copied out octet by octet rather than aliased in
 * place. Six octets of copy buys aligned access for every later comparison
 * and keeps the unaligned reads confined to this one function.
 */
static void Eth_Net_BuildView(const Eth_BufferType *frame,
                              Eth_Net_FrameType *view)
{
    uint32_t i;

    view->raw       = frame->data;
    view->rawLength = frame->length;

    for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
    {
        view->dst.octet[i] = frame->data[ETH_NET_OFF_DST + i];
        view->src.octet[i] = frame->data[ETH_NET_OFF_SRC + i];
    }

    view->etherType     = Eth_Net_ReadBe16(&frame->data[ETH_NET_OFF_TYPE]);
    view->payload       = &frame->data[ETH_HDR_LEN];
    view->payloadLength = (uint16_t)(frame->length - (uint16_t)ETH_HDR_LEN);
}

/**
 * \brief Decide whether a frame is for this station.
 *
 * \param[in] dst Destination address from the frame.
 * \return true when the frame should be processed.
 *
 * \details
 * Unicast to this station, or broadcast. Multicast is rejected: nothing here
 * joins a group, and accepting group traffic would mean answering ARP
 * probes and pings sent to addresses this station does not own.
 */
static bool Eth_Net_AddressedToUs(const Eth_MacAddrType *dst)
{
    bool accept;

    if (Eth_Net_MacEqual(dst, &Eth_NetMac))
    {
        accept = true;
    }
    else if (Eth_Net_MacIsBroadcast(dst))
    {
        accept = true;
    }
    else
    {
        accept = false;
    }

    return accept;
}

/**
 * \brief Hand a filtered frame to the module that owns its EtherType.
 *
 * \param[in] view Parsed frame.
 * \return The handler's result, or ETH_OK when nothing claims the frame.
 *
 * \details
 * An EtherType this build does not implement is not an error. In particular
 * a VLAN-tagged frame (0x8100), an IPv6 frame (0x86DD) and an 802.3
 * length-field frame (a value below 0x0600) all land here and are dropped in
 * silence, which is what a host that does not implement them is supposed to
 * do. They are still counted, because "frames arrive but none are ARP or
 * IPv4" is a diagnosis in itself.
 */
static Eth_ReturnType Eth_Net_Dispatch(const Eth_Net_FrameType *view)
{
    Eth_ReturnType ret;

#if (ETH_CFG_ENABLE_ARP != 0)
    if (view->etherType == (uint16_t)ETH_ETHERTYPE_ARP)
    {
        ret = Eth_Arp_HandleFrame(view);
    }
    else
#endif
    if (view->etherType == (uint16_t)ETH_ETHERTYPE_IPV4)
    {
        ret = Eth_Ipv4_HandleFrame(view);
    }
    else
    {
        ETH_NET_STAT_INC(rxDropped);
        ret = ETH_OK;
    }

    return ret;
}

/* ====================================================================== */
/* Public interface                                                       */
/* ====================================================================== */

Eth_ReturnType Eth_Net_Init(const Eth_MacAddrType *mac, Eth_Ipv4AddrType ip)
{
    Eth_ReturnType ret;
    uint32_t i;

    if ((mac == NULL) || (ip == 0UL))
    {
        ret = ETH_E_PARAM;
    }
    else if ((mac->octet[0] & (uint8_t)ETH_NET_MAC_GROUP_BIT) != 0U)
    {
        /* A station address with the I/G bit set would be answered by every
         * peer's multicast path and never by its unicast filter. It is
         * always a configuration mistake, so refuse it here rather than
         * spend a day wondering why replies vanish. */
        ret = ETH_E_PARAM;
    }
    else
    {
        for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
        {
            Eth_NetMac.octet[i] = mac->octet[i];
        }
        Eth_NetIp      = ip;
        Eth_NetMask    = (Eth_Ipv4AddrType)ETH_CFG_IPV4_NETMASK;
        Eth_NetGateway = (Eth_Ipv4AddrType)ETH_CFG_IPV4_GATEWAY;

#if (ETH_CFG_ENABLE_ARP != 0)
        Eth_Arp_Init();
#if (ETH_CFG_ENABLE_UDP != 0)
        /* Clears every binding. A callback registered before this point does
         * not survive, deliberately: the addresses it would reply from have
         * just changed underneath it. */
        Eth_Udp_Init();
#endif
#if (ETH_CFG_ENABLE_TCP != 0)
        Eth_Tcp_Init();
#endif
#if (ETH_CFG_ENABLE_DHCP != 0)
        /* After UDP, because it binds port 68. The static values become the
         * fallback and the station starts unconfigured. */
        Eth_Dhcp_Init(ip, (Eth_Ipv4AddrType)ETH_CFG_IPV4_NETMASK, (Eth_Ipv4AddrType)ETH_CFG_IPV4_GATEWAY);
#endif
#endif

        /* Counters are cleared here rather than at declaration so that a
         * re-init after a link change gives a fresh, comparable set. */
        Eth_NetStats.rxFrames   = 0UL;
        Eth_NetStats.rxDropped  = 0UL;
        Eth_NetStats.rxArp      = 0UL;
        Eth_NetStats.rxIpv4     = 0UL;
        Eth_NetStats.rxIcmpEcho = 0UL;
        Eth_NetStats.txReplies  = 0UL;
        Eth_NetStats.txErrors   = 0UL;
#if (ETH_CFG_ENABLE_UDP != 0)
        /* Added to the structure later than the rest, and initially not
         * cleared here - which mattered more than it looks. Almost every
         * UDP receive requirement is a SILENT discard, so a counter delta
         * is the only oracle those tests have; a counter that survives a
         * re-initialisation makes every delta measured across one suspect. */
        Eth_NetStats.rxUdp       = 0UL;
        Eth_NetStats.rxUdpNoPort = 0UL;
        Eth_NetStats.rxUdpBadSum = 0UL;
#endif

        Eth_NetReady = true;
        ret = ETH_OK;
    }

    return ret;
}

Eth_ReturnType Eth_Net_HandleFrame(const Eth_BufferType *frame)
{
    Eth_ReturnType ret;
    Eth_Net_FrameType view;

    if ((frame == NULL) || (frame->data == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else if (!Eth_NetReady)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        ETH_NET_STAT_INC(rxFrames);

        if (frame->length < (uint16_t)ETH_HDR_LEN)
        {
            /* Too short to hold a header. The MAC should never deliver such
             * a frame - a runt is dropped in hardware - so this is a symptom
             * of a descriptor bug, not of anything on the wire. */
            ETH_NET_STAT_INC(rxDropped);
            ret = ETH_E_PARAM;
        }
        else
        {
            Eth_Net_BuildView(frame, &view);

            if (Eth_Net_MacIsGroup(&view.src))
            {
                /* A source address with the I/G bit set is malformed: IEEE
                 * 802 source addresses are always individual. It matters
                 * because every reply this layer sends goes back to the
                 * source address of the frame that prompted it, and a
                 * group address there would have the switch flood the reply
                 * to the whole segment on the sender's behalf. */
                ETH_NET_STAT_INC(rxDropped);
                ret = ETH_OK;
            }
            else if (!Eth_Net_AddressedToUs(&view.dst))
            {
                ETH_NET_STAT_INC(rxDropped);
                ret = ETH_OK;
            }
            else
            {
                ret = Eth_Net_Dispatch(&view);
            }
        }
    }

    return ret;
}

const Eth_MacAddrType *Eth_Net_GetMacAddress(void)
{
    return &Eth_NetMac;
}

Eth_Ipv4AddrType Eth_Net_GetIpAddress(void)
{
    return Eth_NetIp;
}

Eth_Ipv4AddrType Eth_Net_GetNetmask(void)
{
    return Eth_NetMask;
}

Eth_Ipv4AddrType Eth_Net_GetGateway(void)
{
    return Eth_NetGateway;
}

Eth_ReturnType Eth_Net_SetAddress(Eth_Ipv4AddrType ip, Eth_Ipv4AddrType mask, Eth_Ipv4AddrType gateway)
{
    Eth_ReturnType ret;

    if ((gateway != 0UL) && (ip != 0UL) && ((gateway & mask) != (ip & mask)))
    {
        /* A gateway we could not reach without a gateway is no gateway. */
        ret = ETH_E_PARAM;
    }
    else
    {
        Eth_NetIp      = ip;
        Eth_NetMask    = mask;
        Eth_NetGateway = gateway;
        ret = ETH_OK;
    }

    return ret;
}

Eth_ReturnType Eth_Net_BeginFrame(Eth_BufferType *buf,
                                  const Eth_MacAddrType *dst,
                                  uint16_t etherType)
{
    Eth_ReturnType ret;
    uint32_t i;

    if ((buf == NULL) || (dst == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        ret = Eth_Mac_ProvideTxBuffer(buf);

        if (ret == ETH_OK)
        {
            if ((buf->data == NULL) || (buf->capacity < (uint16_t)ETH_HDR_LEN))
            {
                /* Unreachable: the MAC lends ETH_FRAME_MAX octets, asserted
                 * above to exceed a header. The check is here so that no
                 * octet is ever written against a capacity that has not been
                 * examined - that invariant is what keeps the write loops
                 * below provably in bounds. */
                ret = ETH_E_NO_BUFFER;
            }
            else
            {
                for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
                {
                    buf->data[ETH_NET_OFF_DST + i] = dst->octet[i];
                    buf->data[ETH_NET_OFF_SRC + i] = Eth_NetMac.octet[i];
                }
                Eth_Net_WriteBe16(&buf->data[ETH_NET_OFF_TYPE], etherType);

                buf->length = (uint16_t)ETH_HDR_LEN;
                ret = ETH_OK;
            }
        }
    }

    return ret;
}

Eth_ReturnType Eth_Net_SendFrame(Eth_BufferType *buf, uint16_t payloadLength)
{
    Eth_ReturnType ret;
    uint16_t total;
    uint16_t sent = payloadLength;
    bool truncated = false;

    if (buf == NULL)
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        if (((uint32_t)payloadLength + (uint32_t)ETH_HDR_LEN) >
            (uint32_t)buf->capacity)
        {
            /* Send what fits instead of refusing. See the note on
             * Eth_Net_SendFrame in the header: refusing would strand the
             * lent descriptor for the lifetime of the program, whereas a
             * short frame is discarded by the peer and costs one round trip.
             * No caller can reach this; the branch exists so that the "every
             * lent buffer is transmitted" invariant has no exceptions. */
            sent = (uint16_t)(buf->capacity - (uint16_t)ETH_HDR_LEN);
            truncated = true;
        }

        total = (uint16_t)(sent + (uint16_t)ETH_HDR_LEN);
        ret = Eth_Mac_Transmit(buf, total);

        if (truncated)
        {
            /* Whatever the MAC said, a truncated frame is not a reply. */
            ETH_NET_STAT_INC(txErrors);
            ret = ETH_E_TOO_LONG;
        }
        else if (ret == ETH_OK)
        {
            ETH_NET_STAT_INC(txReplies);
        }
        else
        {
            ETH_NET_STAT_INC(txErrors);
        }
    }

    return ret;
}

static uint32_t Eth_Net_ChecksumAccumulate(uint32_t sum,
                                   const uint8_t *data,
                                   uint16_t length)
{
    uint32_t total = sum;
    uint32_t i;
    uint32_t len = (uint32_t)length;

    if (data != NULL)
    {
        /* Whole 16-bit words first. A 32-bit accumulator holds 750 words of
         * 0xFFFF with three orders of magnitude to spare, so no intermediate
         * fold is needed inside the loop. */
        for (i = 0U; (i + 1U) < len; i += 2U)
        {
            total += (uint32_t)Eth_Net_ReadBe16(&data[i]);
        }

        if (i < len)
        {
            /* Odd tail octet is the HIGH half of the final word. Placing it
             * in the low half instead gives a different sum, and every peer
             * on the segment would reject the result. */
            total += ((uint32_t)data[i]) << 8;
        }
    }

    return total;
}

static uint16_t Eth_Net_ChecksumFinish(uint32_t sum)
{
    uint32_t folded = sum;

    /* One's-complement fold: a carry out of bit 15 is worth one at bit 0, so
     * the top half is added back into the bottom half until the total fits
     * in 16 bits. Two iterations always suffice; the loop does not rely on
     * that being true. */
    while ((folded >> 16) != 0U)
    {
        folded = (folded & 0xFFFFU) + (folded >> 16);
    }

    return (uint16_t)((~folded) & 0xFFFFU);
}

uint16_t Eth_Net_PseudoChecksum(Eth_Ipv4AddrType src,
                                Eth_Ipv4AddrType dst,
                                uint8_t          protocol,
                                const uint8_t   *segment,
                                uint16_t         length)
{
    uint8_t  pseudo[ETH_NET_PSEUDO_LEN];
    uint32_t sum;

    Eth_Net_WriteBe32(&pseudo[0], src);
    Eth_Net_WriteBe32(&pseudo[4], dst);
    pseudo[8] = 0U;
    pseudo[9] = protocol;
    Eth_Net_WriteBe16(&pseudo[10], length);

    /* Pseudo-header first, segment second. The pseudo-header is a whole
     * number of 16-bit words and the segment is the region whose length may
     * be odd; reversing them would put an odd tail in the middle and
     * misalign every word after it. */
    sum = Eth_Net_ChecksumAccumulate(0U, pseudo, (uint16_t)ETH_NET_PSEUDO_LEN);
    sum = Eth_Net_ChecksumAccumulate(sum, segment, length);

    return Eth_Net_ChecksumFinish(sum);
}

uint16_t Eth_Net_Checksum16(const uint8_t *data, uint16_t length)
{
    uint16_t result;

    if (data == NULL)
    {
        /* 0xFFFF is never a valid stored checksum and never verifies, so a
         * NULL argument fails closed rather than silently passing. */
        result = 0xFFFFU;
    }
    else
    {
        result = Eth_Net_ChecksumFinish(
                     Eth_Net_ChecksumAccumulate(0U, data, length));
    }

    return result;
}

/* Analysis suggests internal linkage because only this file happens to use it
 * today. It is declared in Eth_Net.h as a shared address helper for the
 * protocol handlers; hiding it would push every one of them to hand-roll the
 * same loop. Accepted deviation from MISRA C:2012 Rule 8.7. */
/* cppcheck-suppress staticFunction */
bool Eth_Net_MacEqual(const Eth_MacAddrType *a, const Eth_MacAddrType *b)
{
    bool equal;
    uint32_t i;

    if ((a == NULL) || (b == NULL))
    {
        equal = false;
    }
    else
    {
        equal = true;
        for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
        {
            if (a->octet[i] != b->octet[i])
            {
                equal = false;
            }
        }
    }

    return equal;
}

/* Same accepted deviation from Rule 8.7 as Eth_Net_MacEqual above: exported
 * on purpose in Eth_Net.h, used only in this file so far. */
/* cppcheck-suppress staticFunction */
bool Eth_Net_MacIsBroadcast(const Eth_MacAddrType *a)
{
    return Eth_Net_MacEqual(a, &Eth_Net_BroadcastMac);
}

bool Eth_Net_MacIsGroup(const Eth_MacAddrType *a)
{
    bool group;

    if (a == NULL)
    {
        group = false;
    }
    else
    {
        group = ((a->octet[0] & (uint8_t)ETH_NET_MAC_GROUP_BIT) != 0U);
    }

    return group;
}

void Eth_Net_Count(Eth_Net_CounterType which)
{
    switch (which)
    {
        case ETH_NET_CNT_DROPPED:
            ETH_NET_STAT_INC(rxDropped);
            break;

        case ETH_NET_CNT_ARP:
            ETH_NET_STAT_INC(rxArp);
            break;

        case ETH_NET_CNT_IPV4:
            ETH_NET_STAT_INC(rxIpv4);
            break;

        case ETH_NET_CNT_ICMP_ECHO:
            ETH_NET_STAT_INC(rxIcmpEcho);
            break;

        case ETH_NET_CNT_TX_ERROR:
            ETH_NET_STAT_INC(txErrors);
            break;

        case ETH_NET_CNT_UDP:
            ETH_NET_STAT_INC(rxUdp);
            break;

        case ETH_NET_CNT_UDP_NO_PORT:
            ETH_NET_STAT_INC(rxUdpNoPort);
            break;

        case ETH_NET_CNT_UDP_BAD_SUM:
            ETH_NET_STAT_INC(rxUdpBadSum);
            break;

        default:
            /* MISRA Rule 16.4 requires a default; an unknown counter is not
             * worth a diagnostic of its own, so it is simply not recorded. */
            break;
    }
}

/* Reported unused: the counters are read from a debugger rather than by any
 * in-tree caller. The accessor is declared in Eth_Net.h and is the only
 * supported way for an application to reach them. Accepted deviation. */
void Eth_Net_MainFunction(bool linkUp)
{
#if (ETH_CFG_ENABLE_DHCP != 0)
    Eth_Dhcp_MainFunction(linkUp);
#endif
#if (ETH_CFG_ENABLE_TCP != 0)
    Eth_Tcp_MainFunction(linkUp);
#endif
#if (ETH_CFG_ENABLE_DHCP == 0) && (ETH_CFG_ENABLE_TCP == 0)
    (void)linkUp;
#endif
}

const Eth_Net_StatsType *Eth_Net_GetStats(void)
{
    return &Eth_NetStats;
}

/** \} */ /* end of eth_net */
