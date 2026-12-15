/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    App_Client.c
 * \brief   DNS, HTTP GET and SNTP, each as one request.
 *
 * \addtogroup app_bringup
 * \{
 */

#include <stddef.h>

#include "App_Client.h"
#include "Eth_Net.h"
#include "Eth_Udp.h"
#include "Eth_Tcp.h"
#include "Eth_Dhcp.h"
#include "Eth_Port.h"

#define APP_CLIENT_DNS_PORT     (53U)
#define APP_CLIENT_SNTP_PORT    (123U)
#define APP_CLIENT_NTP_UNIX     (2208988800UL)   /* 1900 to 1970, seconds. */

static App_Client_StateType App_Client_State;
static uint16_t             App_Client_DnsId;
static uint32_t             App_Client_SntpSentMs;
static Eth_Tcp_ConnType     App_Client_HttpConn = ETH_TCP_CONN_NONE;
static uint8_t              App_Client_Request[160];
static uint16_t             App_Client_RequestLen;

/* ====================================================================== */
/* DNS                                                                     */
/* ====================================================================== */

/**
 * \brief Parse a DNS answer for the first A record.
 *
 * \details
 * Names in the answer section are almost always compression pointers back
 * to the question, so the parser handles a name as either labels, a
 * pointer, or labels ending in a pointer, and never follows the pointer:
 * it only needs to know where the name ends.
 */
static void App_Client_DnsParse(const uint8_t *p, uint16_t len)
{
    uint32_t i = 12UL;
    uint32_t qd, an, k, rdlen;
    uint16_t type;
    bool     done = false;

    App_Client_State.dnsRcode = (uint32_t)(p[3] & 0x0FU);
    qd = Eth_Net_ReadBe16(&p[4]);
    an = Eth_Net_ReadBe16(&p[6]);

    /* Skip the questions. */
    for (k = 0UL; (k < qd) && (i < (uint32_t)len); k++)
    {
        while ((i < (uint32_t)len) && (p[i] != 0U) && ((p[i] & 0xC0U) != 0xC0U))
        {
            i += 1UL + (uint32_t)p[i];
        }
        i += ((i < (uint32_t)len) && ((p[i] & 0xC0U) == 0xC0U)) ? 2UL : 1UL;
        i += 4UL;   /* QTYPE, QCLASS */
    }

    /* The answers. */
    for (k = 0UL; (k < an) && !done && (i < (uint32_t)len); k++)
    {
        while ((i < (uint32_t)len) && (p[i] != 0U) && ((p[i] & 0xC0U) != 0xC0U))
        {
            i += 1UL + (uint32_t)p[i];
        }
        i += ((i < (uint32_t)len) && ((p[i] & 0xC0U) == 0xC0U)) ? 2UL : 1UL;
        if ((i + 10UL) > (uint32_t)len)
        {
            break;
        }
        type  = Eth_Net_ReadBe16(&p[i]);
        rdlen = Eth_Net_ReadBe16(&p[i + 8UL]);
        i += 10UL;
        if ((type == 1U) && (rdlen == 4UL) && ((i + 4UL) <= (uint32_t)len))
        {
            App_Client_State.dnsAddress = Eth_Net_ReadBe32(&p[i]);
            done = true;
        }
        i += rdlen;
    }
    App_Client_State.dnsDone = true;
}

static void App_Client_SntpParse(const uint8_t *p, uint16_t len)
{
    uint32_t ntpSeconds;

    if (len >= 48U)
    {
        ntpSeconds = Eth_Net_ReadBe32(&p[40]);              /* Transmit timestamp, seconds. */
        App_Client_State.sntpUnixSeconds = ntpSeconds - APP_CLIENT_NTP_UNIX;
        App_Client_State.sntpRoundTripMs = Eth_Port_GetTimeMs() - App_Client_SntpSentMs;
        App_Client_State.sntpDone = true;
    }
}

/** \brief Both UDP clients share one port; the source port tells them apart. */
static void App_Client_UdpRx(Eth_Ipv4AddrType srcIp, uint16_t srcPort, uint16_t dstPort,
                             const uint8_t *payload, uint16_t length)
{
    (void)srcIp;
    (void)dstPort;

    if ((srcPort == (uint16_t)APP_CLIENT_DNS_PORT) && (length >= 12U) &&
        (Eth_Net_ReadBe16(&payload[0]) == App_Client_DnsId) && ((payload[2] & 0x80U) != 0U))
    {
        App_Client_DnsParse(payload, length);
    }
    else if ((srcPort == (uint16_t)APP_CLIENT_SNTP_PORT) && (length >= 48U))
    {
        App_Client_SntpParse(payload, length);
    }
    else
    {
        /* Not for us. */
    }
}

Eth_ReturnType App_Client_Dns(Eth_Ipv4AddrType server, const char *name)
{
    static uint8_t q[80];
    uint16_t pos;
    uint16_t labelStart;
    uint32_t i;
    Eth_Ipv4AddrType dst = server;
#if (ETH_CFG_ENABLE_DHCP != 0)
    Eth_Dhcp_InfoType d;
#endif

    App_Client_State.dnsDone    = false;
    App_Client_State.dnsAddress = 0UL;
    App_Client_State.dnsRcode   = 0UL;

#if (ETH_CFG_ENABLE_DHCP != 0)
    if (dst == 0UL)
    {
        Eth_Dhcp_GetInfo(&d);
        dst = d.dns;
    }
#endif
    if ((dst == 0UL) || (name == NULL) || (name[0] == (char)0))
    {
        App_Client_State.dnsResult = ETH_E_PARAM;
        return ETH_E_PARAM;
    }

    App_Client_DnsId++;
    Eth_Net_WriteBe16(&q[0], App_Client_DnsId);
    Eth_Net_WriteBe16(&q[2], 0x0100U);      /* Recursion desired. */
    Eth_Net_WriteBe16(&q[4], 1U);           /* One question.      */
    Eth_Net_WriteBe16(&q[6], 0U);
    Eth_Net_WriteBe16(&q[8], 0U);
    Eth_Net_WriteBe16(&q[10], 0U);

    /* The name as length-prefixed labels. */
    pos = 12U;
    labelStart = pos;
    pos++;
    for (i = 0UL; (i < 63UL) && (name[i] != (char)0) && (pos < 76U); i++)
    {
        if (name[i] == '.')
        {
            q[labelStart] = (uint8_t)(pos - labelStart - 1U);
            labelStart = pos;
            pos++;
        }
        else
        {
            q[pos] = (uint8_t)name[i];
            pos++;
        }
    }
    q[labelStart] = (uint8_t)(pos - labelStart - 1U);
    q[pos] = 0U;
    pos++;
    Eth_Net_WriteBe16(&q[pos], 1U);         /* A     */
    Eth_Net_WriteBe16(&q[pos + 2U], 1U);    /* IN    */
    pos = (uint16_t)(pos + 4U);

    App_Client_State.dnsResult = Eth_Udp_Send(dst, (uint16_t)APP_CLIENT_DNS_PORT, (uint16_t)APP_CLIENT_UDP_PORT, q, pos);
    return App_Client_State.dnsResult;
}

/* ====================================================================== */
/* HTTP GET                                                                */
/* ====================================================================== */

static uint16_t App_Client_Put(uint8_t *buf, uint16_t pos, uint16_t max, const char *s)
{
    while ((s[0] != (char)0) && (pos < max))
    {
        buf[pos] = (uint8_t)s[0];
        pos++;
        s = &s[1];
    }
    return pos;
}

static void App_Client_HttpEvent(Eth_Tcp_ConnType conn, Eth_Tcp_EventType event)
{
    static uint8_t chunk[512];
    uint16_t got = 0U;
    uint16_t queued = 0U;
    uint32_t i;

    if (conn != App_Client_HttpConn)
    {
        return;
    }

    switch (event)
    {
        case ETH_TCP_EVENT_CONNECTED:
            App_Client_State.httpConnected = true;
            (void)Eth_Tcp_SetNoDelay(conn, true);
            (void)Eth_Tcp_Send(conn, App_Client_Request, App_Client_RequestLen, &queued);
            break;

        case ETH_TCP_EVENT_DATA:
            do
            {
                (void)Eth_Tcp_Recv(conn, chunk, (uint16_t)sizeof(chunk), &got);
                for (i = 0UL; i < (uint32_t)got; i++)
                {
                    if (App_Client_State.httpBytes < (uint32_t)APP_CLIENT_HTTP_HEAD)
                    {
                        uint8_t ch = chunk[i];
                        App_Client_State.httpHead[App_Client_State.httpBytes] =
                            ((ch >= 32U) && (ch < 127U)) ? ch : (uint8_t)'.';
                        App_Client_State.httpHead[App_Client_State.httpBytes + 1UL] = 0U;
                    }
                    App_Client_State.httpBytes++;
                }
            } while (got > 0U);
            break;

        case ETH_TCP_EVENT_PEER_CLOSED:
            (void)Eth_Tcp_Close(conn);
            break;

        case ETH_TCP_EVENT_CONNECT_FAILED:
        case ETH_TCP_EVENT_ABORTED:
        case ETH_TCP_EVENT_CLOSED:
            App_Client_State.httpDone = true;
            App_Client_HttpConn = ETH_TCP_CONN_NONE;
            break;

        case ETH_TCP_EVENT_ACCEPTED:
        case ETH_TCP_EVENT_SENT:
        default:
            break;
    }
}

Eth_ReturnType App_Client_HttpGet(Eth_Ipv4AddrType ip, uint16_t port, const char *host)
{
    Eth_Tcp_ConnType conn = ETH_TCP_CONN_NONE;
    uint16_t pos;

    if (App_Client_HttpConn != ETH_TCP_CONN_NONE)
    {
        (void)Eth_Tcp_Abort(App_Client_HttpConn);
        App_Client_HttpConn = ETH_TCP_CONN_NONE;
    }
    App_Client_State.httpConnected = false;
    App_Client_State.httpDone      = false;
    App_Client_State.httpBytes     = 0UL;
    App_Client_State.httpHead[0]   = 0U;

    pos = App_Client_Put(App_Client_Request, 0U, (uint16_t)sizeof(App_Client_Request), "GET / HTTP/1.0\r\nHost: ");
    pos = App_Client_Put(App_Client_Request, pos, (uint16_t)sizeof(App_Client_Request), (host != NULL) ? host : "board");
    pos = App_Client_Put(App_Client_Request, pos, (uint16_t)sizeof(App_Client_Request), "\r\nUser-Agent: s32k344\r\nConnection: close\r\n\r\n");
    App_Client_RequestLen = pos;

    App_Client_State.httpResult = Eth_Tcp_Connect(ip, port, &App_Client_HttpEvent, &conn);
    if (App_Client_State.httpResult == ETH_OK)
    {
        App_Client_HttpConn = conn;
    }
    else
    {
        App_Client_State.httpDone = true;
    }
    return App_Client_State.httpResult;
}

/* ====================================================================== */
/* SNTP                                                                    */
/* ====================================================================== */

Eth_ReturnType App_Client_Sntp(Eth_Ipv4AddrType server)
{
    static uint8_t req[48];
    uint32_t i;

    for (i = 0UL; i < 48UL; i++)
    {
        req[i] = 0U;
    }
    req[0] = 0x23U;     /* LI 0, version 4, mode 3 (client). */

    App_Client_State.sntpDone = false;
    App_Client_SntpSentMs = Eth_Port_GetTimeMs();
    App_Client_State.sntpResult = Eth_Udp_Send(server, (uint16_t)APP_CLIENT_SNTP_PORT, (uint16_t)APP_CLIENT_UDP_PORT, req, 48U);
    return App_Client_State.sntpResult;
}

/* ====================================================================== */
/* Public                                                                  */
/* ====================================================================== */

Eth_ReturnType App_Client_Init(void)
{
    App_Client_State.dnsResult  = ETH_E_STATE;
    App_Client_State.httpResult = ETH_E_STATE;
    App_Client_State.sntpResult = ETH_E_STATE;
    App_Client_State.httpHead[0] = 0U;
    App_Client_DnsId = 0x5A00U;

    return Eth_Udp_Bind((uint16_t)APP_CLIENT_UDP_PORT, &App_Client_UdpRx);
}

const App_Client_StateType *App_Client_GetState(void)
{
    return &App_Client_State;
}

/** \} */
