/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    App_Http.c
 * \brief   A status page over HTTP/1.0.
 *
 * \details
 * Everything is built into one static buffer with a handful of formatting
 * helpers - the image links nosys and must not pull printf in. The page is
 * small enough to fit the send ring in one Send(); the code still finishes
 * a partial queue on the next SENT event, because "small enough" is a
 * configuration, not a law.
 *
 * \addtogroup app_bringup
 * \{
 */

#include <stddef.h>

#include "App_Http.h"
#include "Eth_If.h"
#include "Eth_Net.h"
#include "Eth_Ipv4.h"
#include "Eth_Udp.h"
#include "Eth_Tcp.h"
#include "Eth_Dhcp.h"
#include "Eth_Mac_Eqos.h"
#include "Eth_Port.h"

#if (ETH_CFG_ENABLE_TCP != 0)

/** \brief Largest request accepted; the request line is all that matters. */
#define APP_HTTP_REQ_MAX        (512U)
/** \brief The whole response, header and body. */
#define APP_HTTP_RESP_MAX       (7168U)

typedef struct
{
    bool     active;
    bool     gotRequest;
    bool     responseDone;    /**< Every octet handed to the send ring.    */
    uint32_t deadlineMs;      /**< Request timeout, then linger timeout.   */
    uint16_t reqLen;
    uint16_t sent;            /**< Response octets queued so far.          */
    uint8_t  req[APP_HTTP_REQ_MAX];
} App_Http_ConnType;

static App_Http_ConnType   App_Http_Conns[ETH_CFG_TCP_MAX_CONNS];
static App_Http_StatsType  App_Http_Stats;
static uint8_t             App_Http_Resp[APP_HTTP_RESP_MAX];
static uint16_t            App_Http_RespLen;
static Eth_Tcp_ConnType    App_Http_RespOwner = ETH_TCP_CONN_NONE;

/* ====================================================================== */
/* Formatting                                                              */
/* ====================================================================== */

static uint16_t App_Http_PutStr(uint16_t pos, const char *s)
{
    while ((s[0] != (char)0) && (pos < (uint16_t)(APP_HTTP_RESP_MAX - 1U)))
    {
        App_Http_Resp[pos] = (uint8_t)s[0];
        pos++;
        s = &s[1];
    }
    return pos;
}

static uint16_t App_Http_PutU32(uint16_t pos, uint32_t value)
{
    uint8_t  digits[10];
    uint32_t n = 0UL;
    uint32_t v = value;

    do
    {
        digits[n] = (uint8_t)('0' + (v % 10UL));
        v /= 10UL;
        n++;
    } while ((v != 0UL) && (n < 10UL));

    while ((n > 0UL) && (pos < (uint16_t)(APP_HTTP_RESP_MAX - 1U)))
    {
        n--;
        App_Http_Resp[pos] = digits[n];
        pos++;
    }
    return pos;
}

static uint16_t App_Http_PutIp(uint16_t pos, Eth_Ipv4AddrType ip)
{
    pos = App_Http_PutU32(pos, (ip >> 24) & 0xFFUL); pos = App_Http_PutStr(pos, ".");
    pos = App_Http_PutU32(pos, (ip >> 16) & 0xFFUL); pos = App_Http_PutStr(pos, ".");
    pos = App_Http_PutU32(pos, (ip >> 8) & 0xFFUL);  pos = App_Http_PutStr(pos, ".");
    pos = App_Http_PutU32(pos, ip & 0xFFUL);
    return pos;
}

static uint16_t App_Http_PutHex8(uint16_t pos, uint8_t v)
{
    static const char hex[] = "0123456789abcdef";
    char two[3];

    two[0] = hex[(v >> 4) & 0x0FU];
    two[1] = hex[v & 0x0FU];
    two[2] = (char)0;
    return App_Http_PutStr(pos, two);
}

/** \brief One table row: label and number. */
static uint16_t App_Http_Row(uint16_t pos, const char *label, uint32_t value)
{
    pos = App_Http_PutStr(pos, "<tr><td>");
    pos = App_Http_PutStr(pos, label);
    pos = App_Http_PutStr(pos, "</td><td class=n>");
    pos = App_Http_PutU32(pos, value);
    pos = App_Http_PutStr(pos, "</td></tr>");
    return pos;
}

static const char *App_Http_TcpStateName(Eth_Tcp_StateType s)
{
    static const char *const names[] = {
        "CLOSED", "LISTEN", "SYN-SENT", "SYN-RECEIVED", "ESTABLISHED", "FIN-WAIT-1",
        "FIN-WAIT-2", "CLOSE-WAIT", "CLOSING", "LAST-ACK", "TIME-WAIT"
    };
    return ((uint32_t)s < 11UL) ? names[(uint32_t)s] : "?";
}

#if (ETH_CFG_ENABLE_DHCP != 0)
static const char *App_Http_DhcpStateName(Eth_Dhcp_StateType s)
{
    static const char *const names[] = {
        "off", "init", "selecting", "requesting", "bound", "renewing", "rebinding"
    };
    return ((uint32_t)s < 7UL) ? names[(uint32_t)s] : "?";
}
#endif

/* ====================================================================== */
/* The page                                                                */
/* ====================================================================== */

/** \brief The body of GET /: what the station is and what it has counted. */
static uint16_t App_Http_BuildPage(uint16_t pos)
{
    const Eth_MacAddrType    *mac  = Eth_Net_GetMacAddress();
    const Eth_MacStatsType   *m    = Eth_Mac_GetStats();
    const Eth_Net_StatsType  *n    = Eth_Net_GetStats();
    const Eth_Tcp_StatsType  *t    = Eth_Tcp_GetStats();
    Eth_LinkStateType         link;
    Eth_Tcp_ConnInfoType      ci;
    uint32_t                  i;
    uint32_t                  upMs = Eth_Port_GetTimeMs();
#if (ETH_CFG_ENABLE_DHCP != 0)
    Eth_Dhcp_InfoType         d;
#endif

    link.up = false; link.speed = ETH_SPEED_UNKNOWN; link.duplex = ETH_DUPLEX_UNKNOWN;
    (void)Eth_GetLinkState(&link);

    pos = App_Http_PutStr(pos,
        "<!doctype html><html><head><meta charset=utf-8><title>S32K344 Ethernet</title>"
        "<meta http-equiv=refresh content=5>"
        "<style>body{font:15px/1.5 -apple-system,Segoe UI,sans-serif;margin:24px;color:#16212a;background:#f4f7f8}"
        "h1{font-size:22px;margin:0 0 4px}h2{font-size:15px;margin:22px 0 6px;color:#556a75;text-transform:uppercase;letter-spacing:.06em}"
        "table{border-collapse:collapse;min-width:320px}td{padding:3px 14px 3px 0;border-bottom:1px solid #d8e1e5}td.n{text-align:right;font-family:Consolas,monospace}"
        ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(340px,1fr));gap:0 40px}.sub{color:#556a75}</style></head><body>"
        "<h1>FRDM-A-S32K344, bare-metal Ethernet</h1><div class=sub>ARP, IPv4, ICMP, UDP, DHCP, TCP. This page is served by the TCP under test; it refreshes every 5 s.</div>");

    pos = App_Http_PutStr(pos, "<div class=grid><div><h2>Station</h2><table>");
    pos = App_Http_PutStr(pos, "<tr><td>Uptime</td><td class=n>");
    pos = App_Http_PutU32(pos, upMs / 1000UL); pos = App_Http_PutStr(pos, " s</td></tr>");
    pos = App_Http_PutStr(pos, "<tr><td>Link</td><td class=n>");
    pos = App_Http_PutStr(pos, link.up ? "up, " : "down");
    if (link.up)
    {
        pos = App_Http_PutStr(pos, (link.speed == ETH_SPEED_100_MBPS) ? "100 Mbit/s " : "10 Mbit/s ");
        pos = App_Http_PutStr(pos, (link.duplex == ETH_DUPLEX_FULL) ? "full" : "half");
    }
    pos = App_Http_PutStr(pos, "</td></tr><tr><td>MAC</td><td class=n>");
    for (i = 0UL; i < (uint32_t)ETH_MAC_ADDR_LEN; i++)
    {
        if (i > 0UL) { pos = App_Http_PutStr(pos, ":"); }
        pos = App_Http_PutHex8(pos, mac->octet[i]);
    }
    pos = App_Http_PutStr(pos, "</td></tr><tr><td>IPv4</td><td class=n>");
    pos = App_Http_PutIp(pos, Eth_Net_GetIpAddress());
    pos = App_Http_PutStr(pos, "</td></tr><tr><td>Mask</td><td class=n>");
    pos = App_Http_PutIp(pos, Eth_Net_GetNetmask());
    pos = App_Http_PutStr(pos, "</td></tr><tr><td>Gateway</td><td class=n>");
    pos = App_Http_PutIp(pos, Eth_Net_GetGateway());
    pos = App_Http_PutStr(pos, "</td></tr>");
#if (ETH_CFG_ENABLE_DHCP != 0)
    Eth_Dhcp_GetInfo(&d);
    pos = App_Http_PutStr(pos, "<tr><td>DHCP</td><td class=n>");
    pos = App_Http_PutStr(pos, App_Http_DhcpStateName(d.state));
    if (d.fallbackActive) { pos = App_Http_PutStr(pos, " (static fallback)"); }
    pos = App_Http_PutStr(pos, "</td></tr><tr><td>Lease left</td><td class=n>");
    pos = App_Http_PutU32(pos, d.leaseLeftS); pos = App_Http_PutStr(pos, " s of ");
    pos = App_Http_PutU32(pos, d.leaseS); pos = App_Http_PutStr(pos, "</td></tr><tr><td>DHCP server</td><td class=n>");
    pos = App_Http_PutIp(pos, d.server); pos = App_Http_PutStr(pos, "</td></tr>");
    pos = App_Http_Row(pos, "DISCOVER sent", d.discoverSent);
    pos = App_Http_Row(pos, "REQUEST sent", d.requestSent);
    pos = App_Http_Row(pos, "ACK received", d.acksRx);
#endif
    pos = App_Http_PutStr(pos, "</table>");

    pos = App_Http_PutStr(pos, "<h2>MAC and network</h2><table>");
    pos = App_Http_Row(pos, "Frames received", m->rxFrames);
    pos = App_Http_Row(pos, "Frames sent", m->txFrames);
    pos = App_Http_Row(pos, "Receive ring full (frames lost)", m->rxDropped);
    pos = App_Http_Row(pos, "Receive errors", m->rxErrors);
    pos = App_Http_Row(pos, "Transmit errors", m->txErrors);
    pos = App_Http_Row(pos, "ARP received", n->rxArp);
    pos = App_Http_Row(pos, "IPv4 received", n->rxIpv4);
    pos = App_Http_Row(pos, "ICMP echo answered", n->rxIcmpEcho);
    pos = App_Http_Row(pos, "Dropped by the protocol layer", n->rxDropped);
#if (ETH_CFG_ENABLE_UDP != 0)
    pos = App_Http_Row(pos, "UDP delivered", n->rxUdp);
    pos = App_Http_Row(pos, "UDP to no port", n->rxUdpNoPort);
    pos = App_Http_Row(pos, "UDP bad checksum", n->rxUdpBadSum);
#endif
    pos = App_Http_PutStr(pos, "</table></div><div>");

    pos = App_Http_PutStr(pos, "<h2>TCP</h2><table>");
    pos = App_Http_Row(pos, "Segments received", t->rxSegments);
    pos = App_Http_Row(pos, "Segments sent", t->txSegments);
    pos = App_Http_Row(pos, "Data octets received", t->rxDataOctets);
    pos = App_Http_Row(pos, "Data octets sent", t->txDataOctets);
    pos = App_Http_Row(pos, "Connections accepted", t->accepted);
    pos = App_Http_Row(pos, "Connections made", t->connected);
    pos = App_Http_Row(pos, "Closed cleanly", t->closedClean);
    pos = App_Http_Row(pos, "Aborted", t->aborted);
    pos = App_Http_Row(pos, "Refused, pool full", t->refusedBusy);
    pos = App_Http_Row(pos, "Retransmissions (RTO)", t->retransmits);
    pos = App_Http_Row(pos, "Fast retransmits", t->fastRetransmits);
    pos = App_Http_Row(pos, "Duplicate ACKs received", t->dupAcksRx);
    pos = App_Http_Row(pos, "Duplicate ACKs sent", t->dupAcksTx);
    pos = App_Http_Row(pos, "Out of order held", t->rxOooHeld);
    pos = App_Http_Row(pos, "Bad checksum", t->rxBadSum);
    pos = App_Http_Row(pos, "Challenge ACKs", t->challengeAcks);
    pos = App_Http_Row(pos, "RST received", t->rstRx);
    pos = App_Http_Row(pos, "RST sent", t->rstSent);
    pos = App_Http_PutStr(pos, "</table>");

    pos = App_Http_PutStr(pos, "<h2>Connections</h2><table>");
    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_CONNS; i++)
    {
        pos = App_Http_PutStr(pos, "<tr><td>Block ");
        pos = App_Http_PutU32(pos, i);
        pos = App_Http_PutStr(pos, "</td><td class=n>");
        if (Eth_Tcp_GetInfo((Eth_Tcp_ConnType)i, &ci) == ETH_OK)
        {
            pos = App_Http_PutStr(pos, App_Http_TcpStateName(ci.state));
            pos = App_Http_PutStr(pos, ", ");
            pos = App_Http_PutIp(pos, ci.remoteIp);
            pos = App_Http_PutStr(pos, ":");
            pos = App_Http_PutU32(pos, ci.remotePort);
            pos = App_Http_PutStr(pos, " to port ");
            pos = App_Http_PutU32(pos, ci.localPort);
            pos = App_Http_PutStr(pos, ", RTO ");
            pos = App_Http_PutU32(pos, ci.rtoMs);
            pos = App_Http_PutStr(pos, " ms, cwnd ");
            pos = App_Http_PutU32(pos, ci.cwnd);
        }
        else
        {
            pos = App_Http_PutStr(pos, "free");
        }
        pos = App_Http_PutStr(pos, "</td></tr>");
    }
    pos = App_Http_PutStr(pos, "</table>");

    pos = App_Http_PutStr(pos, "<h2>HTTP</h2><table>");
    pos = App_Http_Row(pos, "Requests", App_Http_Stats.requests);
    pos = App_Http_Row(pos, "200", App_Http_Stats.ok200);
    pos = App_Http_Row(pos, "404", App_Http_Stats.notFound404);
    pos = App_Http_Row(pos, "400", App_Http_Stats.bad400);
    pos = App_Http_Row(pos, "408", App_Http_Stats.timeout408);
    pos = App_Http_Row(pos, "Client closed first", App_Http_Stats.clientClosed);
    pos = App_Http_Row(pos, "Closed after linger", App_Http_Stats.lingerClosed);
    if (App_Http_Stats.lastBad[0] != 0U)
    {
        pos = App_Http_PutStr(pos, "<tr><td>Last rejected request</td><td class=n>");
        pos = App_Http_PutStr(pos, (const char *)App_Http_Stats.lastBad);
        pos = App_Http_PutStr(pos, "</td></tr>");
    }
    pos = App_Http_PutStr(pos, "</table></div></div>");
    pos = App_Http_PutStr(pos, "<p class=sub>Design and verification: doc/tcp-design.html. <a href=/stats>/stats</a> is the same as one line of text.</p></body></html>");

    return pos;
}

/** \brief The body of GET /stats: the counters, one line. */
static uint16_t App_Http_BuildStats(uint16_t pos)
{
    const Eth_Tcp_StatsType *t = Eth_Tcp_GetStats();
    const Eth_MacStatsType  *m = Eth_Mac_GetStats();

    pos = App_Http_PutStr(pos, "up=");    pos = App_Http_PutU32(pos, Eth_Port_GetTimeMs());
    pos = App_Http_PutStr(pos, " ip=");   pos = App_Http_PutIp(pos, Eth_Net_GetIpAddress());
    pos = App_Http_PutStr(pos, " rx=");   pos = App_Http_PutU32(pos, t->rxSegments);
    pos = App_Http_PutStr(pos, " tx=");   pos = App_Http_PutU32(pos, t->txSegments);
    pos = App_Http_PutStr(pos, " acc=");  pos = App_Http_PutU32(pos, t->accepted);
    pos = App_Http_PutStr(pos, " cc=");   pos = App_Http_PutU32(pos, t->closedClean);
    pos = App_Http_PutStr(pos, " ab=");   pos = App_Http_PutU32(pos, t->aborted);
    pos = App_Http_PutStr(pos, " rtx=");  pos = App_Http_PutU32(pos, t->retransmits);
    pos = App_Http_PutStr(pos, " frtx="); pos = App_Http_PutU32(pos, t->fastRetransmits);
    pos = App_Http_PutStr(pos, " mrxd="); pos = App_Http_PutU32(pos, m->rxDropped);
    pos = App_Http_PutStr(pos, " http="); pos = App_Http_PutU32(pos, App_Http_Stats.requests);
    pos = App_Http_PutStr(pos, "\n");
    return pos;
}

/* ====================================================================== */
/* Responses                                                               */
/* ====================================================================== */

/**
 * \brief Build a whole response: status line, headers, body.
 *
 * \details
 * The body is built first, past a reserved header area, and the header is
 * then written in front of it with the Content-Length it needs. HTTP/1.0,
 * because there is no keep-alive here and saying so is honest.
 */
static void App_Http_BuildResponse(const char *status, const char *contentType, uint16_t (*body)(uint16_t), bool headOnly)
{
    const uint16_t reserve = 160U;
    uint16_t bodyStart = reserve;
    uint16_t bodyEnd;
    uint16_t hdr;
    uint32_t i;
    uint32_t bodyLen;

    if (body != NULL)
    {
        bodyEnd = body(bodyStart);
    }
    else
    {
        bodyEnd = App_Http_PutStr(bodyStart, status);
        bodyEnd = App_Http_PutStr(bodyEnd, "\n");
    }
    bodyLen = (uint32_t)bodyEnd - (uint32_t)bodyStart;

    /* Header, temporarily built at the far end so it cannot overlap the body. */
    hdr = App_Http_PutStr(0U, "HTTP/1.0 ");
    hdr = App_Http_PutStr(hdr, status);
    hdr = App_Http_PutStr(hdr, "\r\nServer: s32k344\r\nContent-Type: ");
    hdr = App_Http_PutStr(hdr, contentType);
    hdr = App_Http_PutStr(hdr, "\r\nContent-Length: ");
    hdr = App_Http_PutU32(hdr, bodyLen);
    hdr = App_Http_PutStr(hdr, "\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n");

    /* Slide the body down to sit right after the header. hdr < reserve by
     * construction of the reserve; the move is downward, so front to back. */
    if (!headOnly)
    {
        for (i = 0UL; i < bodyLen; i++)
        {
            App_Http_Resp[(uint32_t)hdr + i] = App_Http_Resp[(uint32_t)bodyStart + i];
        }
        App_Http_RespLen = (uint16_t)((uint32_t)hdr + bodyLen);
    }
    else
    {
        App_Http_RespLen = hdr;
    }
}

/** \brief Queue as much of the response as the ring takes; the rest on SENT. */
static void App_Http_Pump(Eth_Tcp_ConnType conn, App_Http_ConnType *c)
{
    uint16_t queued = 0U;

    if (App_Http_RespOwner == conn)
    {
        if (c->sent < App_Http_RespLen)
        {
            (void)Eth_Tcp_Send(conn, &App_Http_Resp[c->sent], (uint16_t)(App_Http_RespLen - c->sent), &queued);
            c->sent = (uint16_t)(c->sent + queued);
            App_Http_Stats.bodyOctets += queued;
        }
        if (c->sent >= App_Http_RespLen)
        {
            c->responseDone   = true;
            c->deadlineMs     = Eth_Port_GetTimeMs() + APP_HTTP_LINGER_MS;
            App_Http_RespOwner = ETH_TCP_CONN_NONE;
        }
    }
}

/** \brief Parse the request line and answer it. */
static void App_Http_Answer(Eth_Tcp_ConnType conn, App_Http_ConnType *c)
{
    const uint8_t *r   = c->req;
    uint16_t       len = c->reqLen;
    uint16_t       i   = 0U;
    uint16_t       pathStart;
    uint16_t       pathLen;
    bool           isGet  = false;
    bool           isHead = false;
    bool           okLine = false;

    c->gotRequest = true;
    App_Http_Stats.requests++;

    if ((len >= 4U) && (r[0] == 'G') && (r[1] == 'E') && (r[2] == 'T') && (r[3] == ' '))
    {
        isGet = true; i = 4U;
    }
    else if ((len >= 5U) && (r[0] == 'H') && (r[1] == 'E') && (r[2] == 'A') && (r[3] == 'D') && (r[4] == ' '))
    {
        isHead = true; i = 5U;
    }
    else
    {
        /* Not a method we serve, or not HTTP at all. */
    }

    /* Absolute-form, "GET http://host/path", is what a proxy - and a
     * browser talking through one - sends; RFC 7230 5.3.2 says a server
     * MUST accept it. Skip the scheme and the host to the path. */
    if (((uint32_t)i + 7UL <= (uint32_t)len) &&
        (r[i] == 'h') && (r[i + 1U] == 't') && (r[i + 2U] == 't') && (r[i + 3U] == 'p') &&
        (r[i + 4U] == ':') && (r[i + 5U] == '/') && (r[i + 6U] == '/'))
    {
        i = (uint16_t)(i + 7U);
        while ((i < len) && (r[i] != '/') && (r[i] != ' ') && (r[i] != '\r') && (r[i] != '\n'))
        {
            i++;
        }
        if ((i >= len) || (r[i] != '/'))
        {
            /* "GET http://host HTTP/1.1": the path is "/". */
            r = (const uint8_t *)"/";
            i = 0U;
            len = 1U;
        }
    }

    pathStart = i;
    while ((i < len) && (r[i] != ' ') && (r[i] != '\r') && (r[i] != '\n'))
    {
        i++;
    }
    pathLen = (uint16_t)(i - pathStart);
    okLine  = (isGet || isHead) && (pathLen > 0U) && (r[pathStart] == '/');

    App_Http_RespOwner = conn;
    c->sent = 0U;

    if (!okLine)
    {
        uint16_t k;

        App_Http_Stats.bad400++;
        /* Keep the start of what was rejected, so the page can show it. */
        for (k = 0U; k < (uint16_t)sizeof(App_Http_Stats.lastBad); k++)
        {
            uint8_t ch = (k < c->reqLen) ? c->req[k] : 0U;
            App_Http_Stats.lastBad[k] = ((ch >= 32U) && (ch < 127U)) ? ch : ((ch == 0U) ? 0U : (uint8_t)'.');
        }
        App_Http_Stats.lastBad[sizeof(App_Http_Stats.lastBad) - 1U] = 0U;
        App_Http_BuildResponse("400 Bad Request", "text/plain", NULL, false);
    }
    else if (pathLen == 1U)
    {
        App_Http_Stats.ok200++;
        App_Http_BuildResponse("200 OK", "text/html; charset=utf-8", &App_Http_BuildPage, isHead);
    }
    else if ((pathLen == 6U) && (r[pathStart + 1U] == 's') && (r[pathStart + 2U] == 't') &&
             (r[pathStart + 3U] == 'a') && (r[pathStart + 4U] == 't') && (r[pathStart + 5U] == 's'))
    {
        App_Http_Stats.ok200++;
        App_Http_BuildResponse("200 OK", "text/plain", &App_Http_BuildStats, isHead);
    }
    else
    {
        App_Http_Stats.notFound404++;
        App_Http_BuildResponse("404 Not Found", "text/plain", NULL, isHead);
    }

    App_Http_Pump(conn, c);
}

/** \brief Has the request's header block ended? */
static bool App_Http_RequestComplete(const App_Http_ConnType *c)
{
    uint16_t i;
    bool     done = false;

    for (i = 0U; (i + 1U < c->reqLen) && !done; i++)
    {
        if ((c->req[i] == '\n') && ((c->req[i + 1U] == '\n') ||
            ((i + 2U < c->reqLen) && (c->req[i + 1U] == '\r') && (c->req[i + 2U] == '\n'))))
        {
            done = true;
        }
    }
    return done;
}

/* ====================================================================== */
/* Events                                                                  */
/* ====================================================================== */

static void App_Http_Event(Eth_Tcp_ConnType conn, Eth_Tcp_EventType event)
{
    App_Http_ConnType *c;
    uint16_t           got = 0U;

    if ((uint32_t)conn >= (uint32_t)ETH_CFG_TCP_MAX_CONNS)
    {
        return;
    }
    c = &App_Http_Conns[conn];

    switch (event)
    {
        case ETH_TCP_EVENT_ACCEPTED:
            c->active       = true;
            c->gotRequest   = false;
            c->responseDone = false;
            c->reqLen       = 0U;
            c->sent         = 0U;
            c->deadlineMs   = Eth_Port_GetTimeMs() + APP_HTTP_REQUEST_TIMEOUT_MS;
            App_Http_Stats.accepted++;
            (void)Eth_Tcp_SetNoDelay(conn, true);
            break;

        case ETH_TCP_EVENT_DATA:
            if (!c->gotRequest)
            {
                (void)Eth_Tcp_Recv(conn, &c->req[c->reqLen], (uint16_t)(APP_HTTP_REQ_MAX - 1U - c->reqLen), &got);
                c->reqLen = (uint16_t)(c->reqLen + got);
                if (App_Http_RequestComplete(c))
                {
                    App_Http_Answer(conn, c);
                }
                else if (c->reqLen >= (uint16_t)(APP_HTTP_REQ_MAX - 1U))
                {
                    /* Headers that never end: not a request we can serve. */
                    c->reqLen = 3U;
                    c->req[0] = 'X'; c->req[1] = 'X'; c->req[2] = 'X';
                    App_Http_Answer(conn, c);
                }
                else
                {
                    /* More to come. */
                }
            }
            else
            {
                /* Anything after the request is drained and ignored. */
                (void)Eth_Tcp_Recv(conn, c->req, (uint16_t)(APP_HTTP_REQ_MAX - 1U), &got);
            }
            break;

        case ETH_TCP_EVENT_SENT:
            App_Http_Pump(conn, c);
            break;

        case ETH_TCP_EVENT_PEER_CLOSED:
            /* The client closed first: what we wanted. Our FIN follows any
             * response still queued. */
            App_Http_Stats.clientClosed++;
            (void)Eth_Tcp_Close(conn);
            break;

        case ETH_TCP_EVENT_ABORTED:
            App_Http_Stats.aborted++;
            c->active = false;
            if (App_Http_RespOwner == conn) { App_Http_RespOwner = ETH_TCP_CONN_NONE; }
            break;

        case ETH_TCP_EVENT_CLOSED:
        default:
            c->active = false;
            if (App_Http_RespOwner == conn) { App_Http_RespOwner = ETH_TCP_CONN_NONE; }
            break;
    }
}

/* ====================================================================== */
/* Public                                                                  */
/* ====================================================================== */

Eth_ReturnType App_Http_Init(uint16_t port)
{
    uint32_t i;

    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_CONNS; i++)
    {
        App_Http_Conns[i].active = false;
    }
    App_Http_RespOwner = ETH_TCP_CONN_NONE;

    return Eth_Tcp_Listen(port, &App_Http_Event);
}

void App_Http_Periodic(void)
{
    uint32_t           now = Eth_Port_GetTimeMs();
    uint32_t           i;
    App_Http_ConnType *c;

    for (i = 0UL; i < (uint32_t)ETH_CFG_TCP_MAX_CONNS; i++)
    {
        c = &App_Http_Conns[i];
        if (c->active && ((uint32_t)(now - c->deadlineMs) < 0x80000000UL))
        {
            if (!c->gotRequest)
            {
                /* Connected, said nothing. */
                c->gotRequest = true;
                App_Http_Stats.timeout408++;
                App_Http_RespOwner = (Eth_Tcp_ConnType)i;
                c->sent = 0U;
                App_Http_BuildResponse("408 Request Timeout", "text/plain", NULL, false);
                App_Http_Pump((Eth_Tcp_ConnType)i, c);
                if (!c->responseDone)
                {
                    c->deadlineMs = now + APP_HTTP_LINGER_MS;
                }
                /* And close ourselves: a client that sent nothing will not
                 * be the one to close. */
                (void)Eth_Tcp_Close((Eth_Tcp_ConnType)i);
                c->active = false;
            }
            else if (c->responseDone)
            {
                /* Answered, and the client is still holding the line. */
                App_Http_Stats.lingerClosed++;
                (void)Eth_Tcp_Close((Eth_Tcp_ConnType)i);
                c->active = false;
            }
            else
            {
                /* Mid-response and the ring is not draining: give it the
                 * linger time again; TCP's own timers decide the rest. */
                c->deadlineMs = now + APP_HTTP_LINGER_MS;
            }
        }
    }
}

const App_Http_StatsType *App_Http_GetStats(void)
{
    return &App_Http_Stats;
}

#endif /* ETH_CFG_ENABLE_TCP */

/** \} */
