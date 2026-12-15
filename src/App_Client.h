/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    App_Client.h
 * \brief   Three small clients that prove the gateway leads somewhere:
 *          DNS, HTTP GET and SNTP.
 *
 * \details
 * Each is started by one call and finishes on its own; the result is read
 * back later. They exist for the routing test: a board on a bench with a
 * real router can resolve a name through the name server its lease named,
 * fetch a page from a host on the internet, and ask a public time server
 * what time it is. Nothing here is a general library; each does exactly
 * one request.
 *
 * \addtogroup app_bringup
 * \{
 */

#ifndef APP_CLIENT_H
#define APP_CLIENT_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"

/** \brief UDP port the DNS and SNTP clients answer on. */
#define APP_CLIENT_UDP_PORT     (1123U)

/** \brief Octets of the HTTP response kept for reading back. */
#define APP_CLIENT_HTTP_HEAD    (96U)

/** \brief Where each client stands. */
typedef struct
{
    /* DNS */
    Eth_ReturnType   dnsResult;      /**< Of the last query sent.            */
    bool             dnsDone;        /**< An answer arrived and was parsed.  */
    Eth_Ipv4AddrType dnsAddress;     /**< The first A record, or 0.          */
    uint32_t         dnsRcode;       /**< The server's response code.        */
    /* HTTP */
    Eth_ReturnType   httpResult;     /**< Of Eth_Tcp_Connect().              */
    bool             httpConnected;
    bool             httpDone;       /**< The peer closed, or we gave up.    */
    uint32_t         httpBytes;      /**< Response octets received in all.   */
    uint8_t          httpHead[APP_CLIENT_HTTP_HEAD + 1U]; /**< Start of it, printable, NUL-terminated. */
    /* SNTP */
    Eth_ReturnType   sntpResult;     /**< Of the request sent.               */
    bool             sntpDone;
    uint32_t         sntpUnixSeconds;/**< Server transmit time, Unix epoch.  */
    uint32_t         sntpRoundTripMs;
} App_Client_StateType;

/** \brief Bind the UDP port; call once after the stack is started. */
Eth_ReturnType App_Client_Init(void);

/**
 * \brief Ask \p server for the A record of \p name.
 * \param[in] server  Name server, or 0 for the one the DHCP lease named.
 * \param[in] name    Host name, dotted, NUL-terminated, up to 63 octets.
 */
Eth_ReturnType App_Client_Dns(Eth_Ipv4AddrType server, const char *name);

/** \brief Connect to \p ip:\p port and send GET / with the given Host header. */
Eth_ReturnType App_Client_HttpGet(Eth_Ipv4AddrType ip, uint16_t port, const char *host);

/** \brief Send one SNTP request to \p server. */
Eth_ReturnType App_Client_Sntp(Eth_Ipv4AddrType server);

/** \brief The clients' state. */
const App_Client_StateType *App_Client_GetState(void);

#endif /* APP_CLIENT_H */

/** \} */
