/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Udp.c
 * \brief   UDP receive demultiplexing and transmit, RFC 768.
 *
 * \addtogroup eth_udp
 * \{
 */

#include <stddef.h>

#include "Eth_Udp.h"
#include "Eth_Net.h"
#include "Eth_Ipv4.h"
#if (ETH_CFG_ENABLE_ARP != 0)
#include "Eth_Arp.h"
#endif

#if (ETH_CFG_ENABLE_UDP != 0)

/* ====================================================================== */
/* Internal state                                                          */
/* ====================================================================== */

/**
 * \brief One entry of the port table.
 *
 * \details
 * A zero \c port means the slot is free. That is not a sentinel chosen for
 * convenience: port 0 is reserved by RFC 768 and cannot be bound, so it can
 * never collide with a real binding.
 */
typedef struct
{
    uint16_t               port;      /**< Bound port, or 0 when free.     */
    Eth_Udp_RxCallbackType callback;  /**< Where matching datagrams go.    */
    bool                   broadcast; /**< Takes broadcast-addressed ones. */
} Eth_Udp_BindingType;

/** \brief The port table. Fixed size; there is no allocator. */
static Eth_Udp_BindingType Eth_Udp_Bindings[ETH_CFG_UDP_MAX_PORTS];

/**
 * \brief IPv4 protocol number for UDP.
 *
 * \details
 * Also summed into the pseudo-header, which is why it is a 16-bit constant
 * here rather than the 8-bit field it occupies in the IP header.
 */
#define ETH_UDP_PROTOCOL        (17U)

/* ====================================================================== */
/* Internal helpers                                                        */
/* ====================================================================== */

/**
 * \brief Find the binding for \p port.
 *
 * \param[in] port Port to look up.
 * \return The entry, or NULL when \p port is not bound.
 */
static Eth_Udp_BindingType *Eth_Udp_Find(uint16_t port)
{
    Eth_Udp_BindingType *found = NULL;
    uint32_t i;

    /* A linear scan of a table that is single digits long. A sorted table or
     * a hash would be slower here once the constant factors are counted, and
     * would have to be maintained by bind and unbind. */
    for (i = 0U; i < (uint32_t)ETH_CFG_UDP_MAX_PORTS; i++)
    {
        if (Eth_Udp_Bindings[i].port == port)
        {
            found = &Eth_Udp_Bindings[i];
            break;
        }
    }

    return found;
}

/**
 * \brief Is \p addr a broadcast address for this station?
 *
 * \param[in] addr Address to test, host order.
 *
 * \details
 * Two forms count. The limited broadcast 255.255.255.255 is always one. The
 * directed broadcast for the configured subnet - the address with every host
 * bit set - is the other, and it is the one a naive implementation misses:
 * with a 255.255.0.0 mask on 169.254.x.x, that is 169.254.255.255, which
 * looks like an ordinary address until it is masked.
 */
static bool Eth_Udp_IsBroadcast(Eth_Ipv4AddrType addr)
{
    /* The station's own view of what a broadcast is, kept in one place. */
    return Eth_Ipv4_IsBroadcastDst(addr);
}


/* ====================================================================== */
/* Public interface                                                        */
/* ====================================================================== */

/* cppcheck-suppress staticFunction ; published in Eth_Udp.h. Kept as a
 * named UDP entry point even though it now forwards, because the header
 * documents it and because "the protocol number is 17" is a UDP fact that
 * ought to live in the UDP module rather than at every call site. */
uint16_t Eth_Udp_PseudoChecksum(Eth_Ipv4AddrType src,
                                Eth_Ipv4AddrType dst,
                                const uint8_t   *datagram,
                                uint16_t         length)
{
    return Eth_Net_PseudoChecksum(src, dst, (uint8_t)ETH_UDP_PROTOCOL,
                                  datagram, length);
}

void Eth_Udp_Init(void)
{
    uint32_t i;

    for (i = 0U; i < (uint32_t)ETH_CFG_UDP_MAX_PORTS; i++)
    {
        Eth_Udp_Bindings[i].port     = 0U;
        Eth_Udp_Bindings[i].callback = NULL;
    }
}

Eth_ReturnType Eth_Udp_Bind(uint16_t port, Eth_Udp_RxCallbackType callback)
{
    return Eth_Udp_BindEx(port, callback, false);
}

Eth_ReturnType Eth_Udp_BindEx(uint16_t port, Eth_Udp_RxCallbackType callback, bool acceptBroadcast)
{
    Eth_ReturnType       ret;
    Eth_Udp_BindingType *slot;

    if ((port == 0U) || (callback == NULL))
    {
        /* Port 0 is "no port" in RFC 768. Binding it would also collide with
         * the free-slot marker, so refusing it keeps the table honest as
         * well as the protocol. */
        ret = ETH_E_PARAM;
    }
    else if (Eth_Udp_Find(port) != NULL)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        slot = Eth_Udp_Find(0U);

        if (slot == NULL)
        {
            ret = ETH_E_NO_BUFFER;
        }
        else
        {
            /* Callback before port. A datagram cannot arrive between these
             * two writes in the current single-context design, but if this
             * is ever called with the receive path running elsewhere, the
             * order that fails safe is the one where the slot only becomes
             * findable after it is fully formed. */
            slot->callback  = callback;
            slot->broadcast = acceptBroadcast;
            slot->port      = port;
            ret             = ETH_OK;
        }
    }

    return ret;
}

Eth_ReturnType Eth_Udp_Unbind(uint16_t port)
{
    Eth_ReturnType       ret;
    Eth_Udp_BindingType *slot;

    if (port == 0U)
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        slot = Eth_Udp_Find(port);

        if (slot == NULL)
        {
            ret = ETH_E_PARAM;
        }
        else
        {
            /* Port first, so the slot stops matching before its callback is
             * cleared. The reverse order leaves a findable entry with a NULL
             * callback for an instant. */
            slot->port     = 0U;
            slot->callback = NULL;
            ret            = ETH_OK;
        }
    }

    return ret;
}

Eth_ReturnType Eth_Udp_Send(Eth_Ipv4AddrType dstIp,
                            uint16_t         dstPort,
                            uint16_t         srcPort,
                            const uint8_t   *payload,
                            uint16_t         length)
{
    Eth_ReturnType   ret;
    Eth_BufferType   buf;
    Eth_MacAddrType  dstMac;
    Eth_Ipv4AddrType nextHop = 0UL;
    Eth_Ipv4AddrType srcIp;
    uint8_t         *ipPayload;
    uint8_t         *udp;
    uint16_t         room;
    uint16_t         hdrLen;
    uint16_t         udpLen;
    uint16_t         sum;
    uint32_t         i;
    bool             broadcast;

    if ((dstPort == 0U) ||
        ((payload == NULL) && (length != 0U)) ||
        (dstIp == 0UL))
    {
        /* Destination port 0 is not addressable. A NULL payload with a
         * non-zero length would be read out of bounds. 0.0.0.0 is "this
         * host" and is not a destination. */
        ret = ETH_E_PARAM;
    }
    else if (length > (uint16_t)ETH_UDP_PAYLOAD_MAX)
    {
        /* Would need fragmenting, which this stack does not do. Refusing is
         * better than truncating: a short datagram is corruption the peer
         * cannot detect, whereas an error the caller can see is not. */
        ret = ETH_E_TOO_LONG;
    }
    else
    {
        srcIp     = Eth_Net_GetIpAddress();
        udpLen    = (uint16_t)((uint16_t)ETH_UDP_HDR_LEN + length);
        broadcast = Eth_Udp_IsBroadcast(dstIp);

        if (broadcast)
        {
            /* No ARP for a broadcast: there is no single host to resolve,
             * and the mapping to the all-ones hardware address is fixed. */
            for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
            {
                dstMac.octet[i] = 0xFFU;
            }
            ret = ETH_OK;
        }
        else
        {
            /* On the subnet, the destination itself; off it, the gateway;
             * neither, and there is nobody to hand the datagram to. */
            ret = Eth_Ipv4_NextHop(dstIp, &nextHop);

            if (ret == ETH_OK)
            {
                ret = Eth_Arp_Lookup(nextHop, &dstMac);

                if (ret != ETH_OK)
                {
                    /* Nowhere to park the datagram while resolution
                     * completes - see the note on Eth_Udp_Send. Ask, report,
                     * and let the caller retry. */
                    (void)Eth_Arp_SendRequest(nextHop);
                    ret = ETH_E_NO_DATA;
                }
            }
        }

        if (ret == ETH_OK)
        {
            ret = Eth_Net_BeginFrame(&buf, &dstMac,
                                     (uint16_t)ETH_ETHERTYPE_IPV4);
        }

        if (ret == ETH_OK)
        {
            ipPayload = &buf.data[ETH_HDR_LEN];
            room      = (uint16_t)(buf.capacity - (uint16_t)ETH_HDR_LEN);

            hdrLen = Eth_Ipv4_BuildHeader(ipPayload,
                                          room,
                                          srcIp,
                                          dstIp,
                                          (uint8_t)ETH_UDP_PROTOCOL,
                                          udpLen);

            if ((hdrLen == 0U) ||
                (((uint32_t)hdrLen + (uint32_t)udpLen) > (uint32_t)room))
            {
                /* Unreachable given the length check above, but the buffer
                 * is already lent. Send the bare header rather than abandon
                 * the descriptor - a lost descriptor never comes back,
                 * whereas a runt frame is discarded by the peer. */
                (void)Eth_Net_SendFrame(&buf, 0U);
                Eth_Net_Count(ETH_NET_CNT_TX_ERROR);
                ret = ETH_E_TOO_LONG;
            }
            else
            {
                udp = &ipPayload[hdrLen];

                Eth_Net_WriteBe16(&udp[ETH_UDP_OFF_SRC_PORT], srcPort);
                Eth_Net_WriteBe16(&udp[ETH_UDP_OFF_DST_PORT], dstPort);
                Eth_Net_WriteBe16(&udp[ETH_UDP_OFF_LENGTH], udpLen);

                /* Zero while the datagram is summed. A stale value here
                 * would be folded into its own checksum. */
                Eth_Net_WriteBe16(&udp[ETH_UDP_OFF_CHECKSUM], 0U);

                for (i = 0U; i < (uint32_t)length; i++)
                {
                    udp[(uint32_t)ETH_UDP_HDR_LEN + i] = payload[i];
                }

                sum = Eth_Udp_PseudoChecksum(srcIp, dstIp, udp, udpLen);

                if (sum == (uint16_t)ETH_UDP_CHECKSUM_NONE)
                {
                    /* A computed zero must go out as all ones, because zero
                     * on the wire already means "no checksum computed". The
                     * two are equal in ones-complement arithmetic, so the
                     * receiver verifies either - but only one of them says
                     * what we mean. */
                    sum = (uint16_t)ETH_UDP_CHECKSUM_ALL_ONES;
                }

                Eth_Net_WriteBe16(&udp[ETH_UDP_OFF_CHECKSUM], sum);

                ret = Eth_Net_SendFrame(&buf,
                                        (uint16_t)(hdrLen + udpLen));
            }
        }
    }

    return ret;
}

Eth_ReturnType Eth_Udp_HandleDatagram(const Eth_Net_FrameType   *frame,
                                      const Eth_Ipv4_HeaderType *ip)
{
    Eth_ReturnType             ret;
    const Eth_Udp_BindingType *slot;
    const uint8_t             *udp;
    uint16_t                   udpLen;
    uint16_t                   srcPort;
    uint16_t                   dstPort;
    uint16_t                   stored;

    (void)frame;

    if ((ip == NULL) || (ip->payload == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else if (ip->payloadLength < (uint16_t)ETH_UDP_HDR_LEN)
    {
        /* Not a whole UDP header. Every field read below would be out of
         * bounds, including the length that everything else is derived
         * from. */
        Eth_Net_Count(ETH_NET_CNT_DROPPED);
        ret = ETH_E_PARAM;
    }
    else
    {
        udp    = ip->payload;
        udpLen = Eth_Net_ReadBe16(&udp[ETH_UDP_OFF_LENGTH]);

        if (udpLen < (uint16_t)ETH_UDP_HDR_LEN)
        {
            /* THE arithmetic trap of this protocol. The length field counts
             * the header as well as the data, so anything below 8 is
             * illegal - and computing (udpLen - 8) on it in uint16_t
             * arithmetic wraps to nearly 65536, which is then used as a
             * payload length. That is a 64 KB read from a 1536-octet buffer.
             * Checked before the subtraction, never after. */
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_E_PARAM;
        }
        else if (udpLen > ip->payloadLength)
        {
            /* Claims more octets than IP delivered. Trusting it would read
             * past the end of the frame. */
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_E_PARAM;
        }
        else
        {
            /* udpLen may legitimately be SHORTER than the IP payload; the
             * remainder is not ours to look at. From here on the UDP length
             * is authoritative, never ip->payloadLength - which is also what
             * makes the checksum come out right, since the pseudo-header
             * carries this same value. */
            srcPort = Eth_Net_ReadBe16(&udp[ETH_UDP_OFF_SRC_PORT]);
            dstPort = Eth_Net_ReadBe16(&udp[ETH_UDP_OFF_DST_PORT]);
            stored  = Eth_Net_ReadBe16(&udp[ETH_UDP_OFF_CHECKSUM]);

            if (dstPort == 0U)
            {
                /* Port 0 can never be bound, so this could not be delivered
                 * in any case; naming it separately from "no such port"
                 * keeps the counters meaningful. */
                Eth_Net_Count(ETH_NET_CNT_DROPPED);
                ret = ETH_OK;
            }
            else if ((stored != (uint16_t)ETH_UDP_CHECKSUM_NONE) &&
                     (Eth_Udp_PseudoChecksum(ip->src, ip->dst, udp, udpLen)
                      != 0U))
            {
                /* A stored zero means the sender computed none, and RFC 768
                 * requires that to be accepted unverified - so the test is
                 * on the stored field FIRST. Comparing a computed checksum
                 * against zero unconditionally would reject exactly those
                 * datagrams the standard says to accept.
                 *
                 * Summing a correct datagram together with its own stored
                 * checksum yields 0xFFFF, whose complement is 0 - so the
                 * verification is a comparison against zero, not against
                 * the stored value. */
                Eth_Net_Count(ETH_NET_CNT_UDP_BAD_SUM);
                ret = ETH_E_PARAM;
            }
            else
            {
                slot = Eth_Udp_Find(dstPort);

                if (slot == NULL)
                {
                    /* Nothing is listening. Dropped in silence: an ICMP port
                     * unreachable would turn one small datagram into a
                     * larger reply sent to whatever source address the
                     * sender claimed, which is an amplifier. RFC 1122 4.1.3.1
                     * says SHOULD, not MUST, and names this trade. */
                    Eth_Net_Count(ETH_NET_CNT_UDP_NO_PORT);
                    ret = ETH_OK;
                }
                else if (Eth_Ipv4_IsBroadcastDst(ip->dst) && !slot->broadcast)
                {
                    /* Addressed to everyone, and this port did not ask to
                     * hear from everyone. Counted with the unbound ports:
                     * from the sender's side it is the same silence. */
                    Eth_Net_Count(ETH_NET_CNT_UDP_NO_PORT);
                    ret = ETH_OK;
                }
                else
                {
                    Eth_Net_Count(ETH_NET_CNT_UDP);

                    slot->callback(ip->src,
                                   srcPort,
                                   dstPort,
                                   &udp[ETH_UDP_HDR_LEN],
                                   (uint16_t)(udpLen -
                                              (uint16_t)ETH_UDP_HDR_LEN));
                    ret = ETH_OK;
                }
            }
        }
    }

    return ret;
}

#if (ETH_CFG_UDP_SELFTEST != 0)

/* ====================================================================== */
/* Self test                                                               */
/*                                                                         */
/* Every case below is a datagram that a normal socket API cannot emit.    */
/* Windows and Linux both compute a correct length and a correct checksum, */
/* and neither will send a UDP length of 3 or a destination port of 0 - so */
/* the receive-side validation, which is the half that matters for safety, */
/* is exactly the half a host-driven test leaves unexercised. These cases  */
/* are therefore built in firmware and fed to Eth_Udp_HandleDatagram()     */
/* directly, which is the same entry point the IPv4 layer uses.            */
/*                                                                         */
/* What this does NOT test is everything below that entry point: the MAC,  */
/* the rings, the IPv4 parser. That is deliberate - those have their own   */
/* tiers, and a test that re-covered them would take longer to fail and    */
/* tell you less about where.                                              */
/* ====================================================================== */

/** \brief Port the self test binds. Arbitrary, and unbound again after. */
#define ETH_UDP_TEST_PORT       (54321U)

/** \brief A port deliberately left unbound. */
#define ETH_UDP_TEST_DEAD_PORT  (54322U)

/** \brief Source address the synthetic datagrams claim to come from. */
#define ETH_UDP_TEST_SRC_IP     (0xC0000201UL)  /* 192.0.2.1, RFC 5737 */

/** \brief Payload octets in the synthetic datagrams. */
#define ETH_UDP_TEST_DATA_LEN   (4U)

/** \brief Scratch datagram: header plus a short payload. */
static uint8_t Eth_Udp_TestBuf[ETH_UDP_HDR_LEN + ETH_UDP_TEST_DATA_LEN];

/** \brief Set by the self test's callback; counts deliveries. */
static uint32_t Eth_Udp_TestDelivered;

/** \brief Payload length the callback last saw. */
static uint16_t Eth_Udp_TestLastLen;

/**
 * \brief Records a delivery. Deliberately does nothing else.
 *
 * \param[in] srcIp   Unused.
 * \param[in] srcPort Unused.
 * \param[in] dstPort Unused.
 * \param[in] payload Unused, but note it is never NULL even at length 0.
 * \param[in] length  Recorded, so a case can assert the length that was
 *                    delivered and not merely that something was.
 */
static void Eth_Udp_TestCallback(Eth_Ipv4AddrType srcIp,
                                 uint16_t         srcPort,
                                 uint16_t         dstPort,
                                 const uint8_t   *payload,
                                 uint16_t         length)
{
    (void)srcIp;
    (void)srcPort;
    (void)dstPort;
    (void)payload;

    Eth_Udp_TestDelivered++;
    Eth_Udp_TestLastLen = length;
}

/**
 * \brief Build a synthetic datagram and hand it to the receive path.
 *
 * \param[in] dstPort   Destination port to write into the header.
 * \param[in] lengthFld Value to write into the UDP length field. Passed
 *                      separately from the real buffer length precisely so
 *                      that it can be made to disagree with it.
 * \param[in] ipPayLen  Length the IPv4 layer will claim it delivered.
 * \param[in] goodSum   true to compute a correct checksum, false to store a
 *                      deliberately wrong one.
 * \param[in] noSum     true to store the "no checksum computed" value, which
 *                      overrides \p goodSum.
 *
 * \return What Eth_Udp_HandleDatagram() returned.
 */
static Eth_ReturnType Eth_Udp_TestFeed(uint16_t dstPort,
                                       uint16_t lengthFld,
                                       uint16_t ipPayLen,
                                       bool     goodSum,
                                       bool     noSum)
{
    Eth_Net_FrameType   frame;
    Eth_Ipv4_HeaderType ip;
    Eth_MacAddrType     zeroMac;
    uint16_t            sum;
    uint32_t            i;

    for (i = 0U; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
    {
        zeroMac.octet[i] = 0U;
    }

    for (i = 0U; i < (uint32_t)ETH_UDP_TEST_DATA_LEN; i++)
    {
        Eth_Udp_TestBuf[(uint32_t)ETH_UDP_HDR_LEN + i] = (uint8_t)(0xA0U + i);
    }

    Eth_Net_WriteBe16(&Eth_Udp_TestBuf[ETH_UDP_OFF_SRC_PORT], 1234U);
    Eth_Net_WriteBe16(&Eth_Udp_TestBuf[ETH_UDP_OFF_DST_PORT], dstPort);
    Eth_Net_WriteBe16(&Eth_Udp_TestBuf[ETH_UDP_OFF_LENGTH], lengthFld);
    Eth_Net_WriteBe16(&Eth_Udp_TestBuf[ETH_UDP_OFF_CHECKSUM], 0U);

    if (noSum)
    {
        sum = (uint16_t)ETH_UDP_CHECKSUM_NONE;
    }
    else
    {
        /* Summed over the length the HEADER claims, which is what a real
         * sender does and what the receiver will re-derive. */
        sum = Eth_Udp_PseudoChecksum((Eth_Ipv4AddrType)ETH_UDP_TEST_SRC_IP,
                                     Eth_Net_GetIpAddress(),
                                     Eth_Udp_TestBuf,
                                     lengthFld);
        if (sum == (uint16_t)ETH_UDP_CHECKSUM_NONE)
        {
            sum = (uint16_t)ETH_UDP_CHECKSUM_ALL_ONES;
        }

        if (!goodSum)
        {
            /* One bit flipped. Enough to fail, and it cannot accidentally
             * land on the "no checksum" encoding. */
            sum ^= 0x0001U;
            if (sum == (uint16_t)ETH_UDP_CHECKSUM_NONE)
            {
                sum = 0x0002U;
            }
        }
    }

    Eth_Net_WriteBe16(&Eth_Udp_TestBuf[ETH_UDP_OFF_CHECKSUM], sum);

    frame.src           = zeroMac;
    frame.dst           = zeroMac;
    frame.etherType     = (uint16_t)ETH_ETHERTYPE_IPV4;
    frame.payload       = Eth_Udp_TestBuf;
    frame.payloadLength = ipPayLen;

    ip.headerLength   = (uint8_t)ETH_IPV4_HDR_MIN_LEN;
    ip.ttl            = (uint8_t)ETH_IPV4_DEFAULT_TTL;
    ip.protocol       = (uint8_t)ETH_UDP_PROTOCOL;
    ip.totalLength    = (uint16_t)((uint16_t)ETH_IPV4_HDR_MIN_LEN + ipPayLen);
    ip.identification = 0U;
    ip.src            = (Eth_Ipv4AddrType)ETH_UDP_TEST_SRC_IP;
    ip.dst            = Eth_Net_GetIpAddress();
    ip.payload        = Eth_Udp_TestBuf;
    ip.payloadLength  = ipPayLen;

    return Eth_Udp_HandleDatagram(&frame, &ip);
}

Eth_ReturnType Eth_Udp_SelfTest(uint32_t *failedCase)
{
    Eth_ReturnType ret;
    Eth_ReturnType got;
    uint32_t       before;
    uint32_t       failed = 0UL;
    const uint16_t full   = (uint16_t)(ETH_UDP_HDR_LEN + ETH_UDP_TEST_DATA_LEN);

    ret = Eth_Udp_Bind((uint16_t)ETH_UDP_TEST_PORT, &Eth_Udp_TestCallback);

    if (ret == ETH_OK)
    {
        Eth_Udp_TestDelivered = 0UL;

        /* --- 1. The control. A correct datagram must be delivered, and its
         * payload length must be the UDP length minus the header - not the
         * IP payload length, and not the buffer length. If this fails,
         * nothing below means anything. */
        before = Eth_Udp_TestDelivered;
        got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_PORT, full, full,
                               true, false);
        if ((got != ETH_OK) ||
            (Eth_Udp_TestDelivered != (before + 1UL)) ||
            (Eth_Udp_TestLastLen != (uint16_t)ETH_UDP_TEST_DATA_LEN))
        {
            failed = 1UL;
        }

        /* --- 2. Checksum absent. RFC 768 makes it optional over IPv4 and a
         * stored zero means "not computed", which MUST be accepted without
         * verification. The natural implementation - compute and compare
         * against zero - rejects exactly these. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_PORT, full, full,
                                   false, true);
            if ((got != ETH_OK) || (Eth_Udp_TestDelivered != (before + 1UL)))
            {
                failed = 2UL;
            }
        }

        /* --- 3. Checksum wrong. Must be dropped, and must NOT reach the
         * callback. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_PORT, full, full,
                                   false, false);
            if ((got == ETH_OK) || (Eth_Udp_TestDelivered != before))
            {
                failed = 3UL;
            }
        }

        /* --- 4. THE arithmetic trap: a UDP length below 8. The field counts
         * the header, so 3 is illegal - and (3 - 8) in uint16_t arithmetic
         * is 65531, which as a payload length is a 64 KB read out of a
         * 1536-octet buffer. A stack that checks the length only against the
         * IP payload length, or that subtracts first and checks after, walks
         * straight off the end here. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_PORT, 3U, full,
                                   true, true);
            if ((got == ETH_OK) || (Eth_Udp_TestDelivered != before))
            {
                failed = 4UL;
            }
        }

        /* --- 5. A UDP length of exactly 7: one below the minimum, the
         * boundary a >= / > slip gets wrong. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_PORT, 7U, full,
                                   true, true);
            if ((got == ETH_OK) || (Eth_Udp_TestDelivered != before))
            {
                failed = 5UL;
            }
        }

        /* --- 6. A UDP length of exactly 8: a header and no payload. Legal,
         * and the other side of the same boundary - it must be DELIVERED,
         * with a zero-length payload. Testing only the rejecting side of a
         * boundary is how a check ends up one out in the safe direction and
         * silently drops valid traffic. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_PORT,
                                   (uint16_t)ETH_UDP_HDR_LEN, full,
                                   true, true);
            if ((got != ETH_OK) ||
                (Eth_Udp_TestDelivered != (before + 1UL)) ||
                (Eth_Udp_TestLastLen != 0U))
            {
                failed = 6UL;
            }
        }

        /* --- 7. A UDP length larger than IP actually delivered. Trusting it
         * reads past the end of the frame. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_PORT,
                                   (uint16_t)(full + 40U), full,
                                   true, true);
            if ((got == ETH_OK) || (Eth_Udp_TestDelivered != before))
            {
                failed = 7UL;
            }
        }

        /* --- 8. A UDP length SHORTER than the IP payload. This one is
         * legal: the remainder is not ours to look at, and the datagram must
         * be delivered with the UDP length honoured, not the IP length. The
         * value asserted is the payload length the callback saw - which is
         * what proves the right length won. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_PORT,
                                   (uint16_t)(ETH_UDP_HDR_LEN + 2U), full,
                                   true, true);
            if ((got != ETH_OK) ||
                (Eth_Udp_TestDelivered != (before + 1UL)) ||
                (Eth_Udp_TestLastLen != 2U))
            {
                failed = 8UL;
            }
        }

        /* --- 9. Destination port 0. Unaddressable by RFC 768 and also the
         * free-slot marker in the port table - so a lookup that did not
         * reject it first would match the first empty slot and call a NULL
         * callback. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed(0U, full, full, true, true);
            if ((got != ETH_OK) || (Eth_Udp_TestDelivered != before))
            {
                /* ETH_OK because a datagram for port 0 is well-formed - it
                 * is correctly DISCARDED, not malformed. Asserting the
                 * return as well as the non-delivery is what distinguishes
                 * "dropped on purpose" from "rejected by an earlier check
                 * for some other reason", which would pass the delivery
                 * test while proving nothing about port 0. */
                failed = 9UL;
            }
        }

        /* --- 10. An unbound port. Dropped, silently, and counted. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_DEAD_PORT, full,
                                   full, true, true);
            if ((got != ETH_OK) || (Eth_Udp_TestDelivered != before))
            {
                failed = 10UL;
            }
        }

        /* --- 11. An IP payload too short to hold a UDP header at all. */
        if (failed == 0UL)
        {
            before = Eth_Udp_TestDelivered;
            got = Eth_Udp_TestFeed((uint16_t)ETH_UDP_TEST_PORT, full, 4U,
                                   true, true);
            if ((got == ETH_OK) || (Eth_Udp_TestDelivered != before))
            {
                failed = 11UL;
            }
        }

        /* --- 12. Binding rules. Rebinding an already-bound port must be
         * refused rather than silently replacing the callback, port 0 must
         * be refused, and a NULL callback must be refused. */
        if (failed == 0UL)
        {
            if ((Eth_Udp_Bind((uint16_t)ETH_UDP_TEST_PORT,
                              &Eth_Udp_TestCallback) != ETH_E_STATE) ||
                (Eth_Udp_Bind(0U, &Eth_Udp_TestCallback) != ETH_E_PARAM) ||
                (Eth_Udp_Bind(1U, NULL) != ETH_E_PARAM) ||
                (Eth_Udp_Unbind((uint16_t)ETH_UDP_TEST_DEAD_PORT)
                 != ETH_E_PARAM))
            {
                failed = 12UL;
            }
        }

        /* --- 13. Transmit refusals. Oversize, port 0, and a NULL payload
         * with a non-zero length must all be refused rather than sent. */
        if (failed == 0UL)
        {
            if ((Eth_Udp_Send((Eth_Ipv4AddrType)ETH_UDP_TEST_SRC_IP, 1U, 1U,
                              Eth_Udp_TestBuf,
                              (uint16_t)(ETH_UDP_PAYLOAD_MAX + 1U))
                 != ETH_E_TOO_LONG) ||
                (Eth_Udp_Send((Eth_Ipv4AddrType)ETH_UDP_TEST_SRC_IP, 0U, 1U,
                              Eth_Udp_TestBuf, 1U) != ETH_E_PARAM) ||
                (Eth_Udp_Send((Eth_Ipv4AddrType)ETH_UDP_TEST_SRC_IP, 1U, 1U,
                              NULL, 1U) != ETH_E_PARAM))
            {
                failed = 13UL;
            }
        }

        /* --- 14. Break the circularity of cases 1 to 3.
         *
         * Those cases build their datagram's checksum by calling
         * Eth_Udp_PseudoChecksum() and then watch the receive path verify
         * it by calling the same function. That proves the function agrees
         * with itself and NOTHING ELSE: corrupt the pseudo-header - wrong
         * protocol number, a dropped length word, no pseudo-header at all -
         * and every one of those cases still passes, while not one real
         * peer on the segment would accept a single datagram.
         *
         * So this case checks the function against a constant computed
         * independently, by hand, from RFC 768 - fixed addresses, fixed
         * ports, a fixed 4-octet payload, and 0x5F89 worked out separately
         * rather than by running this code.
         *
         * What it catches: a wrong protocol byte (gives 0x5F94), a missing
         * length word (0x5F95), an omitted pseudo-header (0xE3AA).
         *
         * What it CANNOT catch, and no checksum test can: the source and
         * destination addresses being summed in the wrong order. They are
         * adjacent and ones-complement addition is commutative, so swapping
         * them is arithmetically invisible. That one is reachable by code
         * review only, and is recorded here so nobody later mistakes this
         * case for full coverage of the pseudo-header. */
        if (failed == 0UL)
        {
            static const uint8_t expectBuf[ETH_UDP_HDR_LEN + 4U] = {
                0x04U, 0xD2U,   /* source port 1234                        */
                0xD4U, 0x31U,   /* destination port 54321                  */
                0x00U, 0x0CU,   /* UDP length 12 = header + 4              */
                0x00U, 0x00U,   /* checksum zero while summing             */
                0xA0U, 0xA1U, 0xA2U, 0xA3U
            };

            if (Eth_Udp_PseudoChecksum(0xC0000201UL, 0xC0000202UL,
                                       expectBuf,
                                       (uint16_t)sizeof(expectBuf)) != 0x5F89U)
            {
                failed = 14UL;
            }
        }

        /* Released on every path, so a failing case does not leave the table
         * holding a port nothing owns. */
        (void)Eth_Udp_Unbind((uint16_t)ETH_UDP_TEST_PORT);

        ret = (failed == 0UL) ? ETH_OK : ETH_E_HARDWARE;
    }

    if (failedCase != NULL)
    {
        *failedCase = failed;
    }

    return ret;
}

#endif /* ETH_CFG_UDP_SELFTEST */

#else /* ETH_CFG_ENABLE_UDP */

/**
 * ISO C requires a translation unit to contain at least one declaration, and
 * this one is empty when UDP is configured out. The typedef is never used
 * and occupies no storage.
 */
typedef int Eth_Udp_EmptyTranslationUnit;

#endif /* ETH_CFG_ENABLE_UDP */

/* The group is closed OUTSIDE the configuration guard, because it is
 * opened outside one - the file-level block at the top of this file runs
 * whatever ETH_CFG_ENABLE_UDP is set to. Closing it inside the guard left
 * the group open whenever UDP was configured out, and every entity
 * documented after this file then joined it. */
/** \} */ /* end of eth_udp */
