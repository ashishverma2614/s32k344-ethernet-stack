/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Dhcp.c
 * \brief   DHCP client, RFC 2131 and RFC 2132.
 *
 * \details
 * One message buffer, one state, a handful of timers. Every message goes
 * out through Eth_Dhcp_Send() and every reply comes in through
 * Eth_Dhcp_Rx(); the self test captures the former and feeds the latter,
 * so the state machine is exercised exactly as the wire would exercise it.
 *
 * \addtogroup eth_dhcp
 * \{
 */

#include <stddef.h>

#include "Eth_Dhcp.h"
#include "Eth_Net.h"
#include "Eth_Ipv4.h"
#include "Eth_Udp.h"
#include "Eth_Arp.h"
#include "Eth_Port.h"

#if (ETH_CFG_ENABLE_DHCP != 0)

/* ====================================================================== */
/* Wire constants, RFC 2131 section 2 and RFC 2132                         */
/* ====================================================================== */

#define ETH_DHCP_SERVER_PORT        (67U)
#define ETH_DHCP_CLIENT_PORT        (68U)

#define ETH_DHCP_OP_REQUEST         (1U)
#define ETH_DHCP_OP_REPLY           (2U)
#define ETH_DHCP_HTYPE_ETHERNET     (1U)
#define ETH_DHCP_FLAG_BROADCAST     (0x8000U)

#define ETH_DHCP_OFF_OP             (0U)
#define ETH_DHCP_OFF_HTYPE          (1U)
#define ETH_DHCP_OFF_HLEN           (2U)
#define ETH_DHCP_OFF_HOPS           (3U)
#define ETH_DHCP_OFF_XID            (4U)
#define ETH_DHCP_OFF_SECS           (8U)
#define ETH_DHCP_OFF_FLAGS          (10U)
#define ETH_DHCP_OFF_CIADDR         (12U)
#define ETH_DHCP_OFF_YIADDR         (16U)
#define ETH_DHCP_OFF_SIADDR         (20U)
#define ETH_DHCP_OFF_GIADDR         (24U)
#define ETH_DHCP_OFF_CHADDR         (28U)
#define ETH_DHCP_OFF_SNAME          (44U)
#define ETH_DHCP_OFF_FILE           (108U)
#define ETH_DHCP_OFF_COOKIE         (236U)
#define ETH_DHCP_OFF_OPTIONS        (240U)

#define ETH_DHCP_COOKIE             (0x63825363UL)

#define ETH_DHCP_OPT_PAD            (0U)
#define ETH_DHCP_OPT_MASK           (1U)
#define ETH_DHCP_OPT_ROUTER         (3U)
#define ETH_DHCP_OPT_DNS            (6U)
#define ETH_DHCP_OPT_HOSTNAME       (12U)
#define ETH_DHCP_OPT_REQUESTED_IP   (50U)
#define ETH_DHCP_OPT_LEASE          (51U)
#define ETH_DHCP_OPT_MSG_TYPE       (53U)
#define ETH_DHCP_OPT_SERVER_ID      (54U)
#define ETH_DHCP_OPT_PARAM_LIST     (55U)
#define ETH_DHCP_OPT_T1             (58U)
#define ETH_DHCP_OPT_T2             (59U)
#define ETH_DHCP_OPT_CLIENT_ID      (61U)
#define ETH_DHCP_OPT_END            (255U)

#define ETH_DHCP_MSG_DISCOVER       (1U)
#define ETH_DHCP_MSG_OFFER          (2U)
#define ETH_DHCP_MSG_REQUEST        (3U)
#define ETH_DHCP_MSG_ACK            (5U)
#define ETH_DHCP_MSG_NAK            (6U)

/** \brief Fixed part plus the options this client ever writes. */
#define ETH_DHCP_MSG_MAX            (320U)

/** \brief Retransmission backoff bounds, milliseconds. */
#define ETH_DHCP_RETRY_MIN_MS       (1000UL)
#define ETH_DHCP_RETRY_MAX_MS       (16000UL)
/** \brief REQUEST retries before going back to DISCOVER. */
#define ETH_DHCP_REQUEST_TRIES      (3U)
/** \brief Interval between REQUESTs while renewing or rebinding. */
#define ETH_DHCP_RENEW_RETRY_MS     (5000UL)
/** \brief Retry sooner when a unicast could not go because ARP was pending. */
#define ETH_DHCP_ARP_RETRY_MS       (300UL)

/** \brief Half the sequence space of the millisecond clock. */
#define ETH_DHCP_TIME_HALF          (0x80000000UL)

/* Option 12 must carry at least one octet (RFC 2132 3.14). */
ETH_STATIC_ASSERT(sizeof(ETH_CFG_DHCP_HOSTNAME) > 1U, dhcp_hostname_not_empty);

/* ====================================================================== */
/* State                                                                   */
/* ====================================================================== */

static Eth_Dhcp_StateType Eth_Dhcp_State = ETH_DHCP_OFF;
static uint32_t           Eth_Dhcp_Xid;
static uint32_t           Eth_Dhcp_XidSalt;
static uint32_t           Eth_Dhcp_StartMs;        /**< When the search began.   */
static uint32_t           Eth_Dhcp_NextMs;         /**< Next timed action.       */
static uint32_t           Eth_Dhcp_RetryMs;        /**< Current DISCOVER backoff.*/
static uint8_t            Eth_Dhcp_RequestTries;
static bool               Eth_Dhcp_LinkWasUp;

static Eth_Ipv4AddrType   Eth_Dhcp_FallbackIp;
static Eth_Ipv4AddrType   Eth_Dhcp_FallbackMask;
static Eth_Ipv4AddrType   Eth_Dhcp_FallbackGw;
static bool               Eth_Dhcp_FallbackActive;

/* What was offered, then what was leased. */
static Eth_Ipv4AddrType   Eth_Dhcp_OfferedIp;
static Eth_Ipv4AddrType   Eth_Dhcp_OfferedMask;
static Eth_Ipv4AddrType   Eth_Dhcp_OfferedGw;
static Eth_Ipv4AddrType   Eth_Dhcp_OfferedDns;
static Eth_Ipv4AddrType   Eth_Dhcp_Server;
static uint32_t           Eth_Dhcp_OfferedLeaseS;
static uint32_t           Eth_Dhcp_OfferedT1S;
static uint32_t           Eth_Dhcp_OfferedT2S;

static Eth_Ipv4AddrType   Eth_Dhcp_LeasedIp;
static uint32_t           Eth_Dhcp_LeaseS;
static uint32_t           Eth_Dhcp_T1S;
static uint32_t           Eth_Dhcp_T2S;
static uint32_t           Eth_Dhcp_BoundMs;

static uint32_t           Eth_Dhcp_DiscoverSent;
static uint32_t           Eth_Dhcp_RequestSent;
static uint32_t           Eth_Dhcp_OffersRx;
static uint32_t           Eth_Dhcp_AcksRx;
static uint32_t           Eth_Dhcp_NaksRx;
static uint32_t           Eth_Dhcp_IgnoredRx;

static uint8_t            Eth_Dhcp_Msg[ETH_DHCP_MSG_MAX];

#if (ETH_CFG_DHCP_SELFTEST != 0)
static uint32_t           Eth_Dhcp_ClockOffset = 0UL;
static bool               Eth_Dhcp_CaptureOn   = false;
static Eth_Ipv4AddrType   Eth_Dhcp_CaptureDst  = 0UL;
static uint16_t           Eth_Dhcp_CaptureLen  = 0U;
static uint32_t           Eth_Dhcp_CaptureCount = 0UL;
#endif

/** \brief One parsed reply: the fields this client acts on. */
typedef struct
{
    uint8_t          msgType;
    Eth_Ipv4AddrType yiaddr;
    Eth_Ipv4AddrType mask;
    Eth_Ipv4AddrType router;
    Eth_Ipv4AddrType dns;
    Eth_Ipv4AddrType serverId;
    uint32_t         leaseS;
    uint32_t         t1S;
    uint32_t         t2S;
} Eth_Dhcp_ReplyType;

/* ====================================================================== */
/* Time                                                                    */
/* ====================================================================== */

static uint32_t Eth_Dhcp_Now(void)
{
#if (ETH_CFG_DHCP_SELFTEST != 0)
    return Eth_Port_GetTimeMs() + Eth_Dhcp_ClockOffset;
#else
    return Eth_Port_GetTimeMs();
#endif
}

static bool Eth_Dhcp_Due(uint32_t now, uint32_t deadline)
{
    return ((uint32_t)(now - deadline) < ETH_DHCP_TIME_HALF);
}

/** \brief Seconds since the lease was granted, saturating. */
static uint32_t Eth_Dhcp_BoundForS(uint32_t now)
{
    return (uint32_t)(now - Eth_Dhcp_BoundMs) / 1000UL;
}

/* ====================================================================== */
/* Building                                                                */
/* ====================================================================== */

static uint16_t Eth_Dhcp_PutOption(uint16_t pos, uint8_t code, const uint8_t *data, uint8_t len)
{
    uint32_t i;

    if (((uint32_t)pos + 2UL + (uint32_t)len) <= ((uint32_t)ETH_DHCP_MSG_MAX - 1UL))
    {
        Eth_Dhcp_Msg[pos] = code;
        Eth_Dhcp_Msg[pos + 1U] = len;
        for (i = 0UL; i < (uint32_t)len; i++)
        {
            Eth_Dhcp_Msg[(uint32_t)pos + 2UL + i] = data[i];
        }
        pos = (uint16_t)(pos + 2U + len);
    }

    return pos;
}

static uint16_t Eth_Dhcp_PutOptionAddr(uint16_t pos, uint8_t code, Eth_Ipv4AddrType addr)
{
    uint8_t b[4];

    Eth_Net_WriteBe32(b, addr);

    return Eth_Dhcp_PutOption(pos, code, b, 4U);
}

/**
 * \brief Build one client message.
 *
 * \param[in] msgType   DISCOVER or REQUEST.
 * \param[in] ciaddr    Our address, only when renewing or rebinding (RFC
 *                      2131 4.3.2 table 5); otherwise 0.
 * \param[in] requested Option 50, or 0 to omit.
 * \param[in] serverId  Option 54, or 0 to omit.
 * \return Message length.
 */
static uint16_t Eth_Dhcp_Build(uint8_t msgType, Eth_Ipv4AddrType ciaddr,
                               Eth_Ipv4AddrType requested, Eth_Ipv4AddrType serverId)
{
    const Eth_MacAddrType *mac = Eth_Net_GetMacAddress();
    static const uint8_t   params[] = {
        (uint8_t)ETH_DHCP_OPT_MASK, (uint8_t)ETH_DHCP_OPT_ROUTER, (uint8_t)ETH_DHCP_OPT_DNS,
        (uint8_t)ETH_DHCP_OPT_LEASE, (uint8_t)ETH_DHCP_OPT_SERVER_ID,
        (uint8_t)ETH_DHCP_OPT_T1, (uint8_t)ETH_DHCP_OPT_T2
    };
    static const char      hostname[] = ETH_CFG_DHCP_HOSTNAME;
    uint8_t                clientId[1U + ETH_MAC_ADDR_LEN];
    uint32_t               i;
    uint16_t               pos;
    uint8_t                nameLen = 0U;

    for (i = 0UL; i < (uint32_t)ETH_DHCP_OFF_OPTIONS; i++)
    {
        Eth_Dhcp_Msg[i] = 0U;
    }
    Eth_Dhcp_Msg[ETH_DHCP_OFF_OP]    = (uint8_t)ETH_DHCP_OP_REQUEST;
    Eth_Dhcp_Msg[ETH_DHCP_OFF_HTYPE] = (uint8_t)ETH_DHCP_HTYPE_ETHERNET;
    Eth_Dhcp_Msg[ETH_DHCP_OFF_HLEN]  = (uint8_t)ETH_MAC_ADDR_LEN;
    Eth_Net_WriteBe32(&Eth_Dhcp_Msg[ETH_DHCP_OFF_XID], Eth_Dhcp_Xid);
    Eth_Net_WriteBe16(&Eth_Dhcp_Msg[ETH_DHCP_OFF_SECS],
                      (uint16_t)(((Eth_Dhcp_Now() - Eth_Dhcp_StartMs) / 1000UL) & 0xFFFFUL));
    /* BROADCAST: we have no address the server could unicast to yet, and a
     * station without an address must not be asked to accept a unicast
     * frame for one (RFC 2131 4.1). Left set when renewing too; harmless. */
    Eth_Net_WriteBe16(&Eth_Dhcp_Msg[ETH_DHCP_OFF_FLAGS], (uint16_t)ETH_DHCP_FLAG_BROADCAST);
    Eth_Net_WriteBe32(&Eth_Dhcp_Msg[ETH_DHCP_OFF_CIADDR], ciaddr);
    for (i = 0UL; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
    {
        Eth_Dhcp_Msg[(uint32_t)ETH_DHCP_OFF_CHADDR + i] = mac->octet[i];
        clientId[1UL + i] = mac->octet[i];
    }
    clientId[0] = (uint8_t)ETH_DHCP_HTYPE_ETHERNET;
    Eth_Net_WriteBe32(&Eth_Dhcp_Msg[ETH_DHCP_OFF_COOKIE], ETH_DHCP_COOKIE);

    pos = (uint16_t)ETH_DHCP_OFF_OPTIONS;
    pos = Eth_Dhcp_PutOption(pos, (uint8_t)ETH_DHCP_OPT_MSG_TYPE, &msgType, 1U);
    pos = Eth_Dhcp_PutOption(pos, (uint8_t)ETH_DHCP_OPT_CLIENT_ID, clientId, (uint8_t)sizeof(clientId));
    if (requested != 0UL)
    {
        pos = Eth_Dhcp_PutOptionAddr(pos, (uint8_t)ETH_DHCP_OPT_REQUESTED_IP, requested);
    }
    if (serverId != 0UL)
    {
        pos = Eth_Dhcp_PutOptionAddr(pos, (uint8_t)ETH_DHCP_OPT_SERVER_ID, serverId);
    }
    /* The literal's own length, less its terminator, capped at what the
     * option carries here. A host name is configuration, not input. */
    nameLen = (uint8_t)(((sizeof(hostname) - 1U) > 63U) ? 63U : (sizeof(hostname) - 1U));
    pos = Eth_Dhcp_PutOption(pos, (uint8_t)ETH_DHCP_OPT_HOSTNAME, (const uint8_t *)hostname, nameLen);
    pos = Eth_Dhcp_PutOption(pos, (uint8_t)ETH_DHCP_OPT_PARAM_LIST, params, (uint8_t)sizeof(params));
    Eth_Dhcp_Msg[pos] = (uint8_t)ETH_DHCP_OPT_END;
    pos++;

    /* BOOTP relays expect at least 300 octets; pad with zeros. */
    while (pos < 300U)
    {
        Eth_Dhcp_Msg[pos] = 0U;
        pos++;
    }

    return pos;
}

/** \brief Send the built message; captured instead when the self test runs. */
static Eth_ReturnType Eth_Dhcp_Send(Eth_Ipv4AddrType dst, uint16_t length)
{
    Eth_ReturnType ret;

#if (ETH_CFG_DHCP_SELFTEST != 0)
    if (Eth_Dhcp_CaptureOn)
    {
        Eth_Dhcp_CaptureDst = dst;
        Eth_Dhcp_CaptureLen = length;
        Eth_Dhcp_CaptureCount++;
        ret = ETH_OK;
    }
    else
#endif
    {
        ret = Eth_Udp_Send(dst, (uint16_t)ETH_DHCP_SERVER_PORT, (uint16_t)ETH_DHCP_CLIENT_PORT,
                           Eth_Dhcp_Msg, length);
    }

    return ret;
}

static void Eth_Dhcp_SendDiscover(void)
{
    uint16_t len = Eth_Dhcp_Build((uint8_t)ETH_DHCP_MSG_DISCOVER, 0UL, 0UL, 0UL);

    (void)Eth_Dhcp_Send(0xFFFFFFFFUL, len);
    Eth_Dhcp_DiscoverSent++;
}

/** \brief REQUEST in SELECTING/REQUESTING form: option 50 and 54, broadcast. */
static void Eth_Dhcp_SendRequestForOffer(void)
{
    uint16_t len = Eth_Dhcp_Build((uint8_t)ETH_DHCP_MSG_REQUEST, 0UL, Eth_Dhcp_OfferedIp, Eth_Dhcp_Server);

    (void)Eth_Dhcp_Send(0xFFFFFFFFUL, len);
    Eth_Dhcp_RequestSent++;
}

/**
 * \brief REQUEST in RENEWING/REBINDING form: ciaddr filled, no 50/54.
 * \return Milliseconds until the next attempt: the usual interval, or a
 *         short one when the unicast could not leave because the server's
 *         hardware address was not yet known (the send asked for it).
 */
static uint32_t Eth_Dhcp_SendRenew(bool unicast)
{
    uint16_t       len = Eth_Dhcp_Build((uint8_t)ETH_DHCP_MSG_REQUEST, Eth_Dhcp_LeasedIp, 0UL, 0UL);
    Eth_ReturnType r   = Eth_Dhcp_Send(unicast ? Eth_Dhcp_Server : 0xFFFFFFFFUL, len);

    if (r == ETH_OK)
    {
        Eth_Dhcp_RequestSent++;
    }

    return (r == ETH_E_NO_DATA) ? ETH_DHCP_ARP_RETRY_MS : ETH_DHCP_RENEW_RETRY_MS;
}

/* ====================================================================== */
/* State changes                                                           */
/* ====================================================================== */

static uint32_t Eth_Dhcp_NewXid(void)
{
    const Eth_MacAddrType *mac = Eth_Net_GetMacAddress();
    uint32_t x = (Eth_Dhcp_Now() * 2654435761UL) ^ Eth_Dhcp_XidSalt;

    x ^= ((uint32_t)mac->octet[3] << 16) | ((uint32_t)mac->octet[4] << 8) | (uint32_t)mac->octet[5];
    Eth_Dhcp_XidSalt += 0x9E3779B9UL;

    return (x == 0UL) ? 1UL : x;
}

static void Eth_Dhcp_ApplyFallback(void)
{
    (void)Eth_Net_SetAddress(Eth_Dhcp_FallbackIp, Eth_Dhcp_FallbackMask, Eth_Dhcp_FallbackGw);
    Eth_Dhcp_FallbackActive = true;
#if (ETH_CFG_DHCP_SELFTEST != 0)
    if (!Eth_Dhcp_CaptureOn)
#endif
    {
        (void)Eth_Arp_Announce();
    }
}

/**
 * \brief Back to the start.
 * \param[in] dropAddress Give the address up (NAK, lease expired) or keep it
 *                        while asking again (link returned).
 */
static void Eth_Dhcp_EnterInit(bool dropAddress)
{
    if (dropAddress)
    {
        Eth_Dhcp_LeasedIp = 0UL;
        Eth_Dhcp_LeaseS   = 0UL;
        (void)Eth_Net_SetAddress(0UL, 0UL, 0UL);
        Eth_Dhcp_FallbackActive = false;
    }
    Eth_Dhcp_State        = ETH_DHCP_INIT;
    Eth_Dhcp_StartMs      = Eth_Dhcp_Now();
    Eth_Dhcp_NextMs       = Eth_Dhcp_StartMs;
    Eth_Dhcp_RetryMs      = ETH_DHCP_RETRY_MIN_MS;
    Eth_Dhcp_RequestTries = 0U;
    Eth_Dhcp_Xid          = Eth_Dhcp_NewXid();
}

static void Eth_Dhcp_EnterBound(const Eth_Dhcp_ReplyType *r, uint32_t now)
{
    Eth_Dhcp_LeasedIp = r->yiaddr;
    Eth_Dhcp_LeaseS   = (r->leaseS == 0UL) ? 3600UL : r->leaseS;
    Eth_Dhcp_T1S      = ((r->t1S != 0UL) && (r->t1S < Eth_Dhcp_LeaseS)) ? r->t1S : (Eth_Dhcp_LeaseS / 2UL);
    Eth_Dhcp_T2S      = ((r->t2S != 0UL) && (r->t2S < Eth_Dhcp_LeaseS)) ? r->t2S : ((Eth_Dhcp_LeaseS / 8UL) * 7UL);
    Eth_Dhcp_BoundMs  = now;
    if (r->serverId != 0UL)
    {
        Eth_Dhcp_Server = r->serverId;
    }
    Eth_Dhcp_OfferedMask = (r->mask != 0UL) ? r->mask : Eth_Dhcp_OfferedMask;
    Eth_Dhcp_OfferedGw   = r->router;
    Eth_Dhcp_OfferedDns  = r->dns;

    (void)Eth_Net_SetAddress(Eth_Dhcp_LeasedIp,
                             (Eth_Dhcp_OfferedMask != 0UL) ? Eth_Dhcp_OfferedMask : Eth_Dhcp_FallbackMask,
                             Eth_Dhcp_OfferedGw);
    Eth_Dhcp_FallbackActive = false;
    Eth_Dhcp_State  = ETH_DHCP_BOUND;
    Eth_Dhcp_NextMs = now + (Eth_Dhcp_T1S * 1000UL);
#if (ETH_CFG_DHCP_SELFTEST != 0)
    if (!Eth_Dhcp_CaptureOn)
#endif
    {
        /* RFC 2131 4.4.1: tell the segment. */
        (void)Eth_Arp_Announce();
    }
}

/* ====================================================================== */
/* Receiving                                                               */
/* ====================================================================== */

/** \brief Parse the options this client cares about. */
static bool Eth_Dhcp_ParseReply(const uint8_t *m, uint16_t length, Eth_Dhcp_ReplyType *r)
{
    uint32_t i = (uint32_t)ETH_DHCP_OFF_OPTIONS;
    uint8_t  code;
    uint8_t  len;
    bool     done = false;
    bool     ok   = true;

    r->msgType  = 0U;
    r->yiaddr   = Eth_Net_ReadBe32(&m[ETH_DHCP_OFF_YIADDR]);
    r->mask     = 0UL;
    r->router   = 0UL;
    r->dns      = 0UL;
    r->serverId = 0UL;
    r->leaseS   = 0UL;
    r->t1S      = 0UL;
    r->t2S      = 0UL;

    while (!done && (i < (uint32_t)length))
    {
        code = m[i];
        if (code == (uint8_t)ETH_DHCP_OPT_END)
        {
            done = true;
        }
        else if (code == (uint8_t)ETH_DHCP_OPT_PAD)
        {
            i++;
        }
        else if ((i + 1UL) >= (uint32_t)length)
        {
            ok = false;
            done = true;
        }
        else
        {
            len = m[i + 1UL];
            if ((i + 2UL + (uint32_t)len) > (uint32_t)length)
            {
                ok = false;
                done = true;
            }
            else
            {
                const uint8_t *v = &m[i + 2UL];

                switch (code)
                {
                    case (uint8_t)ETH_DHCP_OPT_MSG_TYPE:
                        if (len >= 1U) { r->msgType = v[0]; }
                        break;
                    case (uint8_t)ETH_DHCP_OPT_MASK:
                        if (len >= 4U) { r->mask = Eth_Net_ReadBe32(v); }
                        break;
                    case (uint8_t)ETH_DHCP_OPT_ROUTER:
                        if (len >= 4U) { r->router = Eth_Net_ReadBe32(v); }
                        break;
                    case (uint8_t)ETH_DHCP_OPT_DNS:
                        if (len >= 4U) { r->dns = Eth_Net_ReadBe32(v); }
                        break;
                    case (uint8_t)ETH_DHCP_OPT_SERVER_ID:
                        if (len >= 4U) { r->serverId = Eth_Net_ReadBe32(v); }
                        break;
                    case (uint8_t)ETH_DHCP_OPT_LEASE:
                        if (len >= 4U) { r->leaseS = Eth_Net_ReadBe32(v); }
                        break;
                    case (uint8_t)ETH_DHCP_OPT_T1:
                        if (len >= 4U) { r->t1S = Eth_Net_ReadBe32(v); }
                        break;
                    case (uint8_t)ETH_DHCP_OPT_T2:
                        if (len >= 4U) { r->t2S = Eth_Net_ReadBe32(v); }
                        break;
                    default:
                        /* Not ours to interpret. */
                        break;
                }
                i += 2UL + (uint32_t)len;
            }
        }
    }

    return ok && (r->msgType != 0U);
}

/** \brief Every datagram on port 68 lands here. */
static void Eth_Dhcp_Rx(Eth_Ipv4AddrType srcIp, uint16_t srcPort, uint16_t dstPort,
                        const uint8_t *payload, uint16_t length)
{
    const Eth_MacAddrType *mac = Eth_Net_GetMacAddress();
    Eth_Dhcp_ReplyType     r;
    uint32_t               now = Eth_Dhcp_Now();
    uint32_t               i;
    bool                   ours = true;

    (void)srcIp;
    (void)srcPort;
    (void)dstPort;

    if ((payload == NULL) || (length < (uint16_t)ETH_DHCP_OFF_OPTIONS) ||
        (payload[ETH_DHCP_OFF_OP] != (uint8_t)ETH_DHCP_OP_REPLY) ||
        (payload[ETH_DHCP_OFF_HTYPE] != (uint8_t)ETH_DHCP_HTYPE_ETHERNET) ||
        (payload[ETH_DHCP_OFF_HLEN] != (uint8_t)ETH_MAC_ADDR_LEN) ||
        (Eth_Net_ReadBe32(&payload[ETH_DHCP_OFF_COOKIE]) != ETH_DHCP_COOKIE) ||
        (Eth_Net_ReadBe32(&payload[ETH_DHCP_OFF_XID]) != Eth_Dhcp_Xid))
    {
        ours = false;
    }
    else
    {
        for (i = 0UL; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
        {
            if (payload[(uint32_t)ETH_DHCP_OFF_CHADDR + i] != mac->octet[i])
            {
                ours = false;
            }
        }
    }

    if (!ours)
    {
        Eth_Dhcp_IgnoredRx++;
    }
    else if (!Eth_Dhcp_ParseReply(payload, length, &r))
    {
        Eth_Dhcp_IgnoredRx++;
    }
    else if (r.msgType == (uint8_t)ETH_DHCP_MSG_OFFER)
    {
        Eth_Dhcp_OffersRx++;
        if ((Eth_Dhcp_State == ETH_DHCP_SELECTING) && (r.yiaddr != 0UL))
        {
            /* First acceptable offer wins; there is no scoring. */
            Eth_Dhcp_OfferedIp     = r.yiaddr;
            Eth_Dhcp_OfferedMask   = r.mask;
            Eth_Dhcp_OfferedGw     = r.router;
            Eth_Dhcp_OfferedDns    = r.dns;
            Eth_Dhcp_Server        = (r.serverId != 0UL) ? r.serverId : srcIp;
            Eth_Dhcp_OfferedLeaseS = r.leaseS;
            Eth_Dhcp_OfferedT1S    = r.t1S;
            Eth_Dhcp_OfferedT2S    = r.t2S;
            Eth_Dhcp_State         = ETH_DHCP_REQUESTING;
            Eth_Dhcp_RequestTries  = 0U;
            Eth_Dhcp_SendRequestForOffer();
            Eth_Dhcp_NextMs = now + 2000UL;
        }
    }
    else if (r.msgType == (uint8_t)ETH_DHCP_MSG_ACK)
    {
        Eth_Dhcp_AcksRx++;
        if ((Eth_Dhcp_State == ETH_DHCP_REQUESTING) ||
            (Eth_Dhcp_State == ETH_DHCP_RENEWING)   ||
            (Eth_Dhcp_State == ETH_DHCP_REBINDING))
        {
            if (r.yiaddr == 0UL)
            {
                /* An ACK of a renewal may leave yiaddr as before. */
                r.yiaddr = Eth_Dhcp_LeasedIp;
            }
            if (r.mask == 0UL)
            {
                r.mask = Eth_Dhcp_OfferedMask;
            }
            Eth_Dhcp_EnterBound(&r, now);
        }
    }
    else if (r.msgType == (uint8_t)ETH_DHCP_MSG_NAK)
    {
        Eth_Dhcp_NaksRx++;
        if (Eth_Dhcp_State != ETH_DHCP_OFF)
        {
            Eth_Dhcp_EnterInit(true);
        }
    }
    else
    {
        Eth_Dhcp_IgnoredRx++;
    }
}

/* ====================================================================== */
/* Public                                                                  */
/* ====================================================================== */

void Eth_Dhcp_Init(Eth_Ipv4AddrType fallbackIp,
                   Eth_Ipv4AddrType fallbackMask,
                   Eth_Ipv4AddrType fallbackGw)
{
    Eth_Dhcp_FallbackIp     = fallbackIp;
    Eth_Dhcp_FallbackMask   = fallbackMask;
    Eth_Dhcp_FallbackGw     = fallbackGw;
    Eth_Dhcp_FallbackActive = false;
    Eth_Dhcp_LinkWasUp      = false;
    Eth_Dhcp_OfferedIp      = 0UL;
    Eth_Dhcp_OfferedMask    = 0UL;
    Eth_Dhcp_OfferedGw      = 0UL;
    Eth_Dhcp_OfferedDns     = 0UL;
    Eth_Dhcp_Server         = 0UL;
    Eth_Dhcp_OfferedLeaseS  = 0UL;
    Eth_Dhcp_OfferedT1S     = 0UL;
    Eth_Dhcp_OfferedT2S     = 0UL;
    Eth_Dhcp_LeasedIp       = 0UL;
    Eth_Dhcp_LeaseS         = 0UL;
    Eth_Dhcp_T1S            = 0UL;
    Eth_Dhcp_T2S            = 0UL;
    Eth_Dhcp_BoundMs        = 0UL;
    Eth_Dhcp_DiscoverSent   = 0UL;
    Eth_Dhcp_RequestSent    = 0UL;
    Eth_Dhcp_OffersRx       = 0UL;
    Eth_Dhcp_AcksRx         = 0UL;
    Eth_Dhcp_NaksRx         = 0UL;
    Eth_Dhcp_IgnoredRx      = 0UL;

    (void)Eth_Udp_Unbind((uint16_t)ETH_DHCP_CLIENT_PORT);
    (void)Eth_Udp_BindEx((uint16_t)ETH_DHCP_CLIENT_PORT, &Eth_Dhcp_Rx, true);

    (void)Eth_Net_SetAddress(0UL, 0UL, 0UL);
    Eth_Dhcp_EnterInit(false);
}

void Eth_Dhcp_MainFunction(bool linkUp)
{
    uint32_t now = Eth_Dhcp_Now();

    if (!linkUp)
    {
        /* Nothing leaves. The address, if any, is kept: a cable pull is
         * not a lease change. */
        Eth_Dhcp_LinkWasUp = false;
    }
    else
    {
        if (!Eth_Dhcp_LinkWasUp)
        {
            /* Link returned (or arrived): ask again, keeping what we have
             * until the server says otherwise. */
            Eth_Dhcp_LinkWasUp = true;
            if (Eth_Dhcp_State != ETH_DHCP_INIT)
            {
                Eth_Dhcp_EnterInit(false);
            }
            Eth_Dhcp_StartMs = now;
            Eth_Dhcp_NextMs  = now;
        }

        /* The fallback: the static configuration, applied once the search
         * has gone unanswered for long enough, while the search goes on. */
        if ((Eth_Dhcp_LeasedIp == 0UL) && !Eth_Dhcp_FallbackActive &&
            Eth_Dhcp_Due(now, Eth_Dhcp_StartMs + (uint32_t)ETH_CFG_DHCP_FALLBACK_MS))
        {
            Eth_Dhcp_ApplyFallback();
        }

        switch (Eth_Dhcp_State)
        {
            case ETH_DHCP_INIT:
                Eth_Dhcp_SendDiscover();
                Eth_Dhcp_State  = ETH_DHCP_SELECTING;
                Eth_Dhcp_NextMs = now + Eth_Dhcp_RetryMs;
                break;

            case ETH_DHCP_SELECTING:
                if (Eth_Dhcp_Due(now, Eth_Dhcp_NextMs))
                {
                    Eth_Dhcp_RetryMs *= 2UL;
                    if (Eth_Dhcp_RetryMs > ETH_DHCP_RETRY_MAX_MS)
                    {
                        Eth_Dhcp_RetryMs = ETH_DHCP_RETRY_MAX_MS;
                    }
                    Eth_Dhcp_SendDiscover();
                    Eth_Dhcp_NextMs = now + Eth_Dhcp_RetryMs;
                }
                break;

            case ETH_DHCP_REQUESTING:
                if (Eth_Dhcp_Due(now, Eth_Dhcp_NextMs))
                {
                    Eth_Dhcp_RequestTries++;
                    if (Eth_Dhcp_RequestTries >= (uint8_t)ETH_DHCP_REQUEST_TRIES)
                    {
                        Eth_Dhcp_EnterInit(false);
                    }
                    else
                    {
                        Eth_Dhcp_SendRequestForOffer();
                        Eth_Dhcp_NextMs = now + 2000UL;
                    }
                }
                break;

            case ETH_DHCP_BOUND:
                if (Eth_Dhcp_BoundForS(now) >= Eth_Dhcp_T1S)
                {
                    Eth_Dhcp_State  = ETH_DHCP_RENEWING;
                    Eth_Dhcp_NextMs = now + Eth_Dhcp_SendRenew(true);
                }
                break;

            case ETH_DHCP_RENEWING:
                if (Eth_Dhcp_BoundForS(now) >= Eth_Dhcp_T2S)
                {
                    Eth_Dhcp_State  = ETH_DHCP_REBINDING;
                    Eth_Dhcp_NextMs = now + Eth_Dhcp_SendRenew(false);
                }
                else if (Eth_Dhcp_Due(now, Eth_Dhcp_NextMs))
                {
                    Eth_Dhcp_NextMs = now + Eth_Dhcp_SendRenew(true);
                }
                else
                {
                    /* Waiting. */
                }
                break;

            case ETH_DHCP_REBINDING:
                if (Eth_Dhcp_BoundForS(now) >= Eth_Dhcp_LeaseS)
                {
                    /* The lease is over and nobody renewed it: the address
                     * is no longer ours to use (RFC 2131 4.4.5). */
                    Eth_Dhcp_EnterInit(true);
                }
                else if (Eth_Dhcp_Due(now, Eth_Dhcp_NextMs))
                {
                    Eth_Dhcp_NextMs = now + Eth_Dhcp_SendRenew(false);
                }
                else
                {
                    /* Waiting. */
                }
                break;

            case ETH_DHCP_OFF:
            default:
                break;
        }
    }
}

void Eth_Dhcp_GetInfo(Eth_Dhcp_InfoType *info)
{
    uint32_t held;

    if (info != NULL)
    {
        info->state          = Eth_Dhcp_State;
        info->ip             = Eth_Dhcp_LeasedIp;
        info->mask           = (Eth_Dhcp_LeasedIp != 0UL) ? Eth_Net_GetNetmask() : 0UL;
        info->gateway        = (Eth_Dhcp_LeasedIp != 0UL) ? Eth_Dhcp_OfferedGw : 0UL;
        info->server         = Eth_Dhcp_Server;
        info->dns            = Eth_Dhcp_OfferedDns;
        info->leaseS         = Eth_Dhcp_LeaseS;
        info->t1S            = Eth_Dhcp_T1S;
        info->t2S            = Eth_Dhcp_T2S;
        held                 = (Eth_Dhcp_LeasedIp != 0UL) ? Eth_Dhcp_BoundForS(Eth_Dhcp_Now()) : 0UL;
        info->leaseLeftS     = (Eth_Dhcp_LeaseS > held) ? (Eth_Dhcp_LeaseS - held) : 0UL;
        info->fallbackActive = Eth_Dhcp_FallbackActive;
        info->discoverSent   = Eth_Dhcp_DiscoverSent;
        info->requestSent    = Eth_Dhcp_RequestSent;
        info->offersRx       = Eth_Dhcp_OffersRx;
        info->acksRx         = Eth_Dhcp_AcksRx;
        info->naksRx         = Eth_Dhcp_NaksRx;
        info->ignoredRx      = Eth_Dhcp_IgnoredRx;
    }
}

/* ====================================================================== */
/* Self test - D1 of the test plan                                         */
/* ====================================================================== */
#if (ETH_CFG_DHCP_SELFTEST != 0)

#define ETH_DHCP_T_SERVER   (0xA9FE06F4UL)   /* 169.254.6.244  */
#define ETH_DHCP_T_IP       (0xA9FE0632UL)   /* 169.254.6.50   */
#define ETH_DHCP_T_MASK     (0xFFFFFF00UL)
#define ETH_DHCP_T_GW       (0xA9FE06F4UL)
#define ETH_DHCP_T_LEASE    (40UL)

static uint8_t Eth_Dhcp_TReply[ETH_DHCP_MSG_MAX];

/** \brief Find an option in the captured message; returns its value pointer or NULL. */
static const uint8_t *Eth_Dhcp_TFindOption(uint8_t code, uint8_t *lenOut)
{
    uint32_t       i = (uint32_t)ETH_DHCP_OFF_OPTIONS;
    const uint8_t *found = NULL;

    while ((found == NULL) && (i < (uint32_t)Eth_Dhcp_CaptureLen))
    {
        if (Eth_Dhcp_Msg[i] == (uint8_t)ETH_DHCP_OPT_END)
        {
            i = (uint32_t)Eth_Dhcp_CaptureLen;
        }
        else if (Eth_Dhcp_Msg[i] == (uint8_t)ETH_DHCP_OPT_PAD)
        {
            i++;
        }
        else if (Eth_Dhcp_Msg[i] == code)
        {
            found = &Eth_Dhcp_Msg[i + 2UL];
            if (lenOut != NULL) { *lenOut = Eth_Dhcp_Msg[i + 1UL]; }
        }
        else
        {
            i += 2UL + (uint32_t)Eth_Dhcp_Msg[i + 1UL];
        }
    }

    return found;
}

/** \brief Feed a server reply of the given type, with the usual options. */
static void Eth_Dhcp_TFeed(uint8_t msgType, uint32_t xid, Eth_Ipv4AddrType yiaddr,
                           bool withRouter, uint32_t leaseS, bool wrongMac)
{
    const Eth_MacAddrType *mac = Eth_Net_GetMacAddress();
    uint32_t i;
    uint16_t pos;
    uint8_t  b[4];

    for (i = 0UL; i < (uint32_t)ETH_DHCP_OFF_OPTIONS; i++) { Eth_Dhcp_TReply[i] = 0U; }
    Eth_Dhcp_TReply[ETH_DHCP_OFF_OP]    = (uint8_t)ETH_DHCP_OP_REPLY;
    Eth_Dhcp_TReply[ETH_DHCP_OFF_HTYPE] = (uint8_t)ETH_DHCP_HTYPE_ETHERNET;
    Eth_Dhcp_TReply[ETH_DHCP_OFF_HLEN]  = (uint8_t)ETH_MAC_ADDR_LEN;
    Eth_Net_WriteBe32(&Eth_Dhcp_TReply[ETH_DHCP_OFF_XID], xid);
    Eth_Net_WriteBe32(&Eth_Dhcp_TReply[ETH_DHCP_OFF_YIADDR], yiaddr);
    Eth_Net_WriteBe32(&Eth_Dhcp_TReply[ETH_DHCP_OFF_SIADDR], ETH_DHCP_T_SERVER);
    for (i = 0UL; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
    {
        Eth_Dhcp_TReply[(uint32_t)ETH_DHCP_OFF_CHADDR + i] = wrongMac ? (uint8_t)0x5AU : mac->octet[i];
    }
    Eth_Net_WriteBe32(&Eth_Dhcp_TReply[ETH_DHCP_OFF_COOKIE], ETH_DHCP_COOKIE);

    pos = (uint16_t)ETH_DHCP_OFF_OPTIONS;
    Eth_Dhcp_TReply[pos] = (uint8_t)ETH_DHCP_OPT_MSG_TYPE; Eth_Dhcp_TReply[pos + 1U] = 1U; Eth_Dhcp_TReply[pos + 2U] = msgType; pos = (uint16_t)(pos + 3U);
    Eth_Dhcp_TReply[pos] = (uint8_t)ETH_DHCP_OPT_SERVER_ID; Eth_Dhcp_TReply[pos + 1U] = 4U; Eth_Net_WriteBe32(&Eth_Dhcp_TReply[pos + 2U], ETH_DHCP_T_SERVER); pos = (uint16_t)(pos + 6U);
    if (msgType != (uint8_t)ETH_DHCP_MSG_NAK)
    {
        Eth_Dhcp_TReply[pos] = (uint8_t)ETH_DHCP_OPT_MASK; Eth_Dhcp_TReply[pos + 1U] = 4U; Eth_Net_WriteBe32(&Eth_Dhcp_TReply[pos + 2U], ETH_DHCP_T_MASK); pos = (uint16_t)(pos + 6U);
        if (withRouter)
        {
            Eth_Dhcp_TReply[pos] = (uint8_t)ETH_DHCP_OPT_ROUTER; Eth_Dhcp_TReply[pos + 1U] = 4U; Eth_Net_WriteBe32(&Eth_Dhcp_TReply[pos + 2U], ETH_DHCP_T_GW); pos = (uint16_t)(pos + 6U);
        }
        Eth_Dhcp_TReply[pos] = (uint8_t)ETH_DHCP_OPT_LEASE; Eth_Dhcp_TReply[pos + 1U] = 4U; Eth_Net_WriteBe32(&Eth_Dhcp_TReply[pos + 2U], leaseS); pos = (uint16_t)(pos + 6U);
        Eth_Net_WriteBe32(b, 0x08080808UL);
        Eth_Dhcp_TReply[pos] = (uint8_t)ETH_DHCP_OPT_DNS; Eth_Dhcp_TReply[pos + 1U] = 4U;
        for (i = 0UL; i < 4UL; i++) { Eth_Dhcp_TReply[(uint32_t)pos + 2UL + i] = b[i]; }
        pos = (uint16_t)(pos + 6U);
    }
    Eth_Dhcp_TReply[pos] = (uint8_t)ETH_DHCP_OPT_END; pos++;

    Eth_Dhcp_Rx(ETH_DHCP_T_SERVER, (uint16_t)ETH_DHCP_SERVER_PORT, (uint16_t)ETH_DHCP_CLIENT_PORT,
                Eth_Dhcp_TReply, pos);
}

static uint32_t Eth_Dhcp_TCapXid(void)
{
    return Eth_Net_ReadBe32(&Eth_Dhcp_Msg[ETH_DHCP_OFF_XID]);
}

Eth_ReturnType Eth_Dhcp_SelfTest(uint32_t *failedCase)
{
    uint32_t         failed = 0UL;
    uint32_t         caps;
    uint32_t         i;
    uint8_t          olen = 0U;
    const uint8_t   *opt;
    const Eth_MacAddrType *mac = Eth_Net_GetMacAddress();
    Eth_Ipv4AddrType savedIp   = Eth_Net_GetIpAddress();
    Eth_Ipv4AddrType savedMask = Eth_Net_GetNetmask();
    Eth_Ipv4AddrType savedGw   = Eth_Net_GetGateway();
    Eth_Ipv4AddrType fbIp      = Eth_Dhcp_FallbackIp;
    Eth_Ipv4AddrType fbMask    = Eth_Dhcp_FallbackMask;
    Eth_Ipv4AddrType fbGw      = Eth_Dhcp_FallbackGw;
    Eth_Dhcp_InfoType info;

    Eth_Dhcp_CaptureOn    = true;
    Eth_Dhcp_CaptureCount = 0UL;
    Eth_Dhcp_ClockOffset  = 0UL;
    Eth_Dhcp_Init(0xC0A80032UL, 0xFFFFFF00UL, 0xC0A80001UL);   /* 192.168.0.50/24 via .1 */

    /* ---- 1: DISCOVER, as RFC 2131 describes it. */
    Eth_Dhcp_MainFunction(true);
    if ((Eth_Dhcp_State != ETH_DHCP_SELECTING) || (Eth_Dhcp_CaptureCount != 1UL) ||
        (Eth_Dhcp_CaptureDst != 0xFFFFFFFFUL) || (Eth_Dhcp_CaptureLen < 300U) ||
        (Eth_Dhcp_Msg[ETH_DHCP_OFF_OP] != 1U) || (Eth_Dhcp_Msg[ETH_DHCP_OFF_HTYPE] != 1U) ||
        (Eth_Dhcp_Msg[ETH_DHCP_OFF_HLEN] != 6U) ||
        (Eth_Net_ReadBe16(&Eth_Dhcp_Msg[ETH_DHCP_OFF_FLAGS]) != 0x8000U) ||
        (Eth_Net_ReadBe32(&Eth_Dhcp_Msg[ETH_DHCP_OFF_COOKIE]) != ETH_DHCP_COOKIE) ||
        (Eth_Net_GetIpAddress() != 0UL))
    {
        failed = 1UL;
    }
    for (i = 0UL; (i < (uint32_t)ETH_MAC_ADDR_LEN) && (failed == 0UL); i++)
    {
        if (Eth_Dhcp_Msg[(uint32_t)ETH_DHCP_OFF_CHADDR + i] != mac->octet[i]) { failed = 1UL; }
    }
    if (failed == 0UL)
    {
        opt = Eth_Dhcp_TFindOption((uint8_t)ETH_DHCP_OPT_MSG_TYPE, &olen);
        if ((opt == NULL) || (olen != 1U) || (opt[0] != (uint8_t)ETH_DHCP_MSG_DISCOVER)) { failed = 1UL; }
        opt = Eth_Dhcp_TFindOption((uint8_t)ETH_DHCP_OPT_PARAM_LIST, &olen);
        if ((opt == NULL) || (olen < 5U)) { failed = 1UL; }
        opt = Eth_Dhcp_TFindOption((uint8_t)ETH_DHCP_OPT_HOSTNAME, &olen);
        if ((opt == NULL) || (olen == 0U)) { failed = 1UL; }
        if (Eth_Dhcp_TFindOption((uint8_t)ETH_DHCP_OPT_REQUESTED_IP, NULL) != NULL) { failed = 1UL; }
    }

    /* ---- 2: a foreign OFFER (wrong xid, wrong chaddr) is ignored; ours moves
     * the client to REQUESTING and the REQUEST names the offer and the server. */
    if (failed == 0UL)
    {
        Eth_Dhcp_TFeed((uint8_t)ETH_DHCP_MSG_OFFER, Eth_Dhcp_TCapXid() ^ 1UL, ETH_DHCP_T_IP, true, ETH_DHCP_T_LEASE, false);
        Eth_Dhcp_TFeed((uint8_t)ETH_DHCP_MSG_OFFER, Eth_Dhcp_TCapXid(), ETH_DHCP_T_IP, true, ETH_DHCP_T_LEASE, true);
        if ((Eth_Dhcp_State != ETH_DHCP_SELECTING) || (Eth_Dhcp_IgnoredRx != 2UL)) { failed = 2UL; }
        caps = Eth_Dhcp_CaptureCount;
        Eth_Dhcp_TFeed((uint8_t)ETH_DHCP_MSG_OFFER, Eth_Dhcp_TCapXid(), ETH_DHCP_T_IP, true, ETH_DHCP_T_LEASE, false);
        if ((Eth_Dhcp_State != ETH_DHCP_REQUESTING) || (Eth_Dhcp_CaptureCount != (caps + 1UL)) ||
            (Eth_Dhcp_CaptureDst != 0xFFFFFFFFUL) || (Eth_Net_GetIpAddress() != 0UL))
        {
            failed = 2UL;
        }
        opt = Eth_Dhcp_TFindOption((uint8_t)ETH_DHCP_OPT_MSG_TYPE, &olen);
        if ((opt == NULL) || (opt[0] != (uint8_t)ETH_DHCP_MSG_REQUEST)) { failed = 2UL; }
        opt = Eth_Dhcp_TFindOption((uint8_t)ETH_DHCP_OPT_REQUESTED_IP, &olen);
        if ((opt == NULL) || (olen != 4U) || (Eth_Net_ReadBe32(opt) != ETH_DHCP_T_IP)) { failed = 2UL; }
        opt = Eth_Dhcp_TFindOption((uint8_t)ETH_DHCP_OPT_SERVER_ID, &olen);
        if ((opt == NULL) || (olen != 4U) || (Eth_Net_ReadBe32(opt) != ETH_DHCP_T_SERVER)) { failed = 2UL; }
    }

    /* ---- 3: ACK binds: address, mask, gateway applied; T1 = lease/2. */
    if (failed == 0UL)
    {
        Eth_Dhcp_TFeed((uint8_t)ETH_DHCP_MSG_ACK, Eth_Dhcp_TCapXid(), ETH_DHCP_T_IP, true, ETH_DHCP_T_LEASE, false);
        Eth_Dhcp_GetInfo(&info);
        if ((Eth_Dhcp_State != ETH_DHCP_BOUND) || (Eth_Net_GetIpAddress() != ETH_DHCP_T_IP) ||
            (Eth_Net_GetNetmask() != ETH_DHCP_T_MASK) || (Eth_Net_GetGateway() != ETH_DHCP_T_GW) ||
            (info.t1S != (ETH_DHCP_T_LEASE / 2UL)) || (info.t2S != ((ETH_DHCP_T_LEASE / 8UL) * 7UL)) ||
            (info.leaseS != ETH_DHCP_T_LEASE) || info.fallbackActive || (info.dns != 0x08080808UL))
        {
            failed = 3UL;
        }
    }

    /* ---- 4: past T1, a unicast REQUEST to the server with ciaddr set and
     * no option 50; past T2 with no answer, a broadcast one. */
    if (failed == 0UL)
    {
        caps = Eth_Dhcp_CaptureCount;
        Eth_Dhcp_ClockOffset += (ETH_DHCP_T_LEASE / 2UL) * 1000UL + 500UL;
        Eth_Dhcp_MainFunction(true);
        if ((Eth_Dhcp_State != ETH_DHCP_RENEWING) || (Eth_Dhcp_CaptureCount != (caps + 1UL)) ||
            (Eth_Dhcp_CaptureDst != ETH_DHCP_T_SERVER) ||
            (Eth_Net_ReadBe32(&Eth_Dhcp_Msg[ETH_DHCP_OFF_CIADDR]) != ETH_DHCP_T_IP) ||
            (Eth_Dhcp_TFindOption((uint8_t)ETH_DHCP_OPT_REQUESTED_IP, NULL) != NULL) ||
            (Eth_Net_GetIpAddress() != ETH_DHCP_T_IP))
        {
            failed = 4UL;
        }
        caps = Eth_Dhcp_CaptureCount;
        Eth_Dhcp_ClockOffset += (ETH_DHCP_T_LEASE * 1000UL * 3UL) / 8UL + 500UL;    /* past T2 */
        Eth_Dhcp_MainFunction(true);
        if ((Eth_Dhcp_State != ETH_DHCP_REBINDING) || (Eth_Dhcp_CaptureCount != (caps + 1UL)) ||
            (Eth_Dhcp_CaptureDst != 0xFFFFFFFFUL))
        {
            failed = 4UL;
        }
    }

    /* ---- 5: an ACK while rebinding renews the lease from now. */
    if (failed == 0UL)
    {
        Eth_Dhcp_TFeed((uint8_t)ETH_DHCP_MSG_ACK, Eth_Dhcp_TCapXid(), ETH_DHCP_T_IP, true, ETH_DHCP_T_LEASE, false);
        Eth_Dhcp_GetInfo(&info);
        if ((Eth_Dhcp_State != ETH_DHCP_BOUND) || (info.leaseLeftS < (ETH_DHCP_T_LEASE - 1UL)) ||
            (Eth_Net_GetIpAddress() != ETH_DHCP_T_IP))
        {
            failed = 5UL;
        }
    }

    /* ---- 6: the lease runs out with no answer: address dropped, back to
     * DISCOVER; then the fallback applies after ETH_CFG_DHCP_FALLBACK_MS. */
    if (failed == 0UL)
    {
        Eth_Dhcp_ClockOffset += (ETH_DHCP_T_LEASE / 2UL) * 1000UL + 500UL;
        Eth_Dhcp_MainFunction(true);                              /* RENEWING */
        Eth_Dhcp_ClockOffset += (ETH_DHCP_T_LEASE * 1000UL * 3UL) / 8UL + 500UL;
        Eth_Dhcp_MainFunction(true);                              /* REBINDING */
        Eth_Dhcp_ClockOffset += (ETH_DHCP_T_LEASE / 8UL) * 1000UL + 500UL;
        caps = Eth_Dhcp_CaptureCount;
        Eth_Dhcp_MainFunction(true);                              /* expired -> INIT */
        Eth_Dhcp_MainFunction(true);                              /* INIT -> DISCOVER */
        if ((Eth_Dhcp_State != ETH_DHCP_SELECTING) || (Eth_Net_GetIpAddress() != 0UL) ||
            (Eth_Dhcp_CaptureCount != (caps + 1UL)) || (Eth_Dhcp_CaptureDst != 0xFFFFFFFFUL))
        {
            failed = 6UL;
        }
        Eth_Dhcp_ClockOffset += (uint32_t)ETH_CFG_DHCP_FALLBACK_MS + 100UL;
        Eth_Dhcp_MainFunction(true);
        Eth_Dhcp_GetInfo(&info);
        if (!info.fallbackActive || (Eth_Net_GetIpAddress() != 0xC0A80032UL) ||
            (Eth_Net_GetNetmask() != 0xFFFFFF00UL) || (Eth_Net_GetGateway() != 0xC0A80001UL) ||
            (Eth_Dhcp_State != ETH_DHCP_SELECTING))
        {
            failed = 6UL;
        }
    }

    /* ---- 7: DISCOVER backs off 1, 2, 4 ... 16 s and no further; a late
     * OFFER and ACK replace the fallback; a NAK drops everything. */
    if (failed == 0UL)
    {
        uint32_t expected = ETH_DHCP_RETRY_MIN_MS;
        /* From a fresh INIT, so the backoff is measured from its first step
         * and not from wherever case 6 left it. */
        Eth_Dhcp_EnterInit(false);
        Eth_Dhcp_MainFunction(true);
        for (i = 0UL; (i < 6UL) && (failed == 0UL); i++)
        {
            caps = Eth_Dhcp_CaptureCount;
            Eth_Dhcp_ClockOffset += expected - 100UL;
            Eth_Dhcp_MainFunction(true);
            if (Eth_Dhcp_CaptureCount != caps) { failed = 7UL; }     /* too early */
            Eth_Dhcp_ClockOffset += 200UL;
            Eth_Dhcp_MainFunction(true);
            if (Eth_Dhcp_CaptureCount != (caps + 1UL)) { failed = 7UL; }
            expected = (expected * 2UL > ETH_DHCP_RETRY_MAX_MS) ? ETH_DHCP_RETRY_MAX_MS : (expected * 2UL);
        }
        Eth_Dhcp_TFeed((uint8_t)ETH_DHCP_MSG_OFFER, Eth_Dhcp_TCapXid(), ETH_DHCP_T_IP, false, ETH_DHCP_T_LEASE, false);
        Eth_Dhcp_TFeed((uint8_t)ETH_DHCP_MSG_ACK,   Eth_Dhcp_TCapXid(), ETH_DHCP_T_IP, false, ETH_DHCP_T_LEASE, false);
        Eth_Dhcp_GetInfo(&info);
        if ((Eth_Dhcp_State != ETH_DHCP_BOUND) || info.fallbackActive ||
            (Eth_Net_GetIpAddress() != ETH_DHCP_T_IP) || (Eth_Net_GetGateway() != 0UL))
        {
            failed = 7UL;       /* This lease had no router: gateway must be none. */
        }
        Eth_Dhcp_TFeed((uint8_t)ETH_DHCP_MSG_NAK, Eth_Dhcp_TCapXid(), 0UL, false, 0UL, false);
        if ((Eth_Dhcp_State != ETH_DHCP_INIT) || (Eth_Net_GetIpAddress() != 0UL) || (Eth_Dhcp_NaksRx != 1UL))
        {
            failed = 7UL;
        }
    }

    /* Restore: the client as it was before, the station address as found. */
    Eth_Dhcp_CaptureOn   = false;
    Eth_Dhcp_ClockOffset = 0UL;
    Eth_Dhcp_Init(fbIp, fbMask, fbGw);
    (void)Eth_Net_SetAddress(savedIp, savedMask, savedGw);

    if (failedCase != NULL)
    {
        *failedCase = failed;
    }

    return (failed == 0UL) ? ETH_OK : ETH_E_HARDWARE;
}

#endif /* ETH_CFG_DHCP_SELFTEST */

#else /* ETH_CFG_ENABLE_DHCP */

typedef int Eth_Dhcp_EmptyTranslationUnit;

#endif /* ETH_CFG_ENABLE_DHCP */

/** \} */
