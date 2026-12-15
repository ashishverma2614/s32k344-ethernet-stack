/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Icmp.c
 * \brief   Implementation of ICMP echo request handling.
 *
 * \details
 * An echo reply is the request with three changes: the type octet becomes 0,
 * the checksum is recomputed, and the IPv4 source and destination are
 * swapped. Everything else - the identifier, the sequence number and the
 * whole of the payload - must come back unaltered, because that is what the
 * sender matches the reply against. A ping utility that gets its data back
 * changed reports it as a corrupted packet, which is a far more confusing
 * failure than no reply at all.
 *
 * \par Where the echoed data comes from, and where it stops
 * The data is copied out of the receive buffer using the length the IPv4
 * header declared, not the length the MAC delivered. Those differ for every
 * small ping: a 32-octet Linux ping produces a 74-octet frame, but a
 * default-size Windows ping produces a datagram of 60 octets in a frame the
 * MAC has padded to 60 as well, and on the shortest possible request the
 * padding is 18 octets of whatever the previous frame left in the DMA
 * buffer. Echoing the padding back would be both wrong and a small
 * disclosure of memory contents to whoever sent the ping. The IPv4 parser
 * has already excluded it; this module simply never looks past the length it
 * was given.
 */

#include "Eth_Icmp.h"

#if (ETH_CFG_ENABLE_ICMP != 0)

#include "Eth_Types.h"
#include "Eth_Cfg.h"
#include "Eth_Net.h"
#include "Eth_Ipv4.h"

/**
 * \addtogroup eth_icmp
 * \{
 */

/* ====================================================================== */
/* Internal helpers                                                       */
/* ====================================================================== */

/**
 * \brief Build and send an echo reply for a validated echo request.
 *
 * \param[in] frame  The received frame, for the peer's hardware address.
 * \param[in] ip     The parsed IPv4 header of the request.
 * \param[in] msg    First octet of the received ICMP message.
 * \param[in] msgLen Length of the ICMP message, from the IPv4 header.
 *
 * \return ETH_OK when the reply was queued, otherwise the failure that
 *         prevented it.
 *
 * \details
 * The reply is unicast to the hardware address the request arrived from, so
 * no ARP lookup is needed: whoever is pinging this station has already
 * resolved it, and their address is sitting in the frame that just arrived.
 * Using the frame's source address rather than the cache also means a reply
 * is possible even when the cache is full of other peers.
 */
static Eth_ReturnType Eth_Icmp_SendEchoReply(const Eth_Net_FrameType *frame,
                                             const Eth_Ipv4_HeaderType *ip,
                                             const uint8_t *msg,
                                             uint16_t msgLen)
{
    Eth_ReturnType ret;
    Eth_BufferType buf;
    uint8_t *payload;
    uint8_t *reply;
    uint16_t room;
    uint16_t hdrLen;
    uint16_t sum;
    uint32_t i;

    /* The size of the reply is already known to fit - the caller checked
     * msgLen against ETH_ICMP_MSG_MAX - so from here on the only path out
     * passes through Eth_Net_SendFrame and the lent descriptor is always
     * returned to the ring. */
    ret = Eth_Net_BeginFrame(&buf, &frame->src, (uint16_t)ETH_ETHERTYPE_IPV4);

    if (ret == ETH_OK)
    {
        payload = &buf.data[ETH_HDR_LEN];
        room    = (uint16_t)(buf.capacity - (uint16_t)ETH_HDR_LEN);

        hdrLen = Eth_Ipv4_BuildHeader(payload,
                                      room,
                                      Eth_Net_GetIpAddress(),
                                      ip->src,
                                      (uint8_t)ETH_IPV4_PROTO_ICMP,
                                      msgLen);

        if ((hdrLen == 0U) ||
            (((uint32_t)hdrLen + (uint32_t)msgLen) > (uint32_t)room))
        {
            /* Unreachable given the caller's length check and the MAC's
             * ETH_FRAME_MAX capacity. Send the bare Ethernet header rather
             * than abandon the buffer: a lost descriptor is permanent,
             * whereas a frame with no payload is discarded by the peer. */
            (void)Eth_Net_SendFrame(&buf, 0U);
            Eth_Net_Count(ETH_NET_CNT_TX_ERROR);
            ret = ETH_E_TOO_LONG;
        }
        else
        {
            reply = &payload[hdrLen];

            reply[ETH_ICMP_OFF_TYPE] = (uint8_t)ETH_ICMP_TYPE_ECHO_REP;
            reply[ETH_ICMP_OFF_CODE] = (uint8_t)ETH_ICMP_CODE_ECHO;

            /* Zero while the message is summed; a stale value here would be
             * folded into the new checksum. */
            Eth_Net_WriteBe16(&reply[ETH_ICMP_OFF_CHECKSUM], 0U);

            /* Identifier, sequence number and payload are echoed verbatim
             * from offset 4 onward - the sender matches the reply on all
             * three, and alters none of them between request and reply. */
            for (i = (uint32_t)ETH_ICMP_OFF_ID; i < (uint32_t)msgLen; i++)
            {
                reply[i] = msg[i];
            }

            /* Full recompute rather than an RFC 1624 incremental update.
             * The message is at most 1480 octets, so this is well under a
             * thousand cycles on a core that has nothing else to do, and it
             * has no end-around-carry edge case to get wrong. */
            sum = Eth_Net_Checksum16(reply, msgLen);
            Eth_Net_WriteBe16(&reply[ETH_ICMP_OFF_CHECKSUM], sum);

            ret = Eth_Net_SendFrame(&buf, (uint16_t)(hdrLen + msgLen));
        }
    }

    return ret;
}

/* ====================================================================== */
/* Public interface                                                       */
/* ====================================================================== */

Eth_ReturnType Eth_Icmp_HandleDatagram(const Eth_Net_FrameType *frame,
                                       const Eth_Ipv4_HeaderType *ip)
{
    Eth_ReturnType ret;
    const uint8_t *msg;
    uint16_t msgLen;

    if ((frame == NULL) || (ip == NULL) || (ip->payload == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else if (ip->payloadLength < (uint16_t)ETH_ICMP_HDR_LEN)
    {
        /* Not even a complete ICMP header. The type octet might be there,
         * but the checksum and identifier are not. */
        Eth_Net_Count(ETH_NET_CNT_DROPPED);
        ret = ETH_E_PARAM;
    }
    else
    {
        msg    = ip->payload;
        msgLen = ip->payloadLength;

        if (msg[ETH_ICMP_OFF_TYPE] != (uint8_t)ETH_ICMP_TYPE_ECHO_REQ)
        {
            /* Some other ICMP type, including the echo replies to any
             * request this station sent. Nothing here consumes them. */
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_OK;
        }
        else if (msg[ETH_ICMP_OFF_CODE] != (uint8_t)ETH_ICMP_CODE_ECHO)
        {
            /* RFC 792 defines exactly one code for an echo request. A
             * different one means the sender and this station disagree
             * about what the message is, so answering it is guesswork. */
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_OK;
        }
        else if (Eth_Net_Checksum16(msg, msgLen) != 0U)
        {
            /* Unlike the IPv4 header checksum, this one covers the payload,
             * so it is the only check that the data about to be echoed back
             * arrived intact. Answering a corrupt request would return
             * corrupt data and make the peer report a phantom fault. */
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_E_PARAM;
        }
        else if (msgLen > (uint16_t)ETH_ICMP_MSG_MAX)
        {
            /* The request itself arrived - so the peer's path MTU allows it
             * - but a reply of the same size would have to be fragmented,
             * and this station does not fragment. Dropping leaves the peer
             * reporting a lost packet, which is the truth. */
            Eth_Net_Count(ETH_NET_CNT_DROPPED);
            ret = ETH_E_TOO_LONG;
        }
        else
        {
            Eth_Net_Count(ETH_NET_CNT_ICMP_ECHO);
            ret = Eth_Icmp_SendEchoReply(frame, ip, msg, msgLen);
        }
    }

    return ret;
}

/** \} */ /* end of eth_icmp */

#else /* ETH_CFG_ENABLE_ICMP */

/**
 * ISO C requires a translation unit to contain at least one declaration, and
 * this one is empty when ICMP is configured out. The typedef is never used
 * and occupies no storage.
 */
typedef int Eth_Icmp_EmptyTranslationUnit;

#endif /* ETH_CFG_ENABLE_ICMP */
