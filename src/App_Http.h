/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    App_Http.h
 * \brief   A status page over HTTP/1.0, the first application on the TCP.
 *
 * \details
 * Serves one page, GET /, describing the station and every counter the
 * stack keeps; /stats returns the same counters as one line of text for a
 * script. Anything else is 404. The request must arrive within
 * APP_HTTP_REQUEST_TIMEOUT_MS or the connection gets a 408 and is closed.
 *
 * The response carries "Connection: close" and the server then WAITS for
 * the client to close first. That is deliberate: whoever closes first
 * holds TIME-WAIT for 2 MSL, and a server with two connection blocks that
 * closed first would refuse the third request for a minute. A client that
 * lingers past APP_HTTP_LINGER_MS is closed anyway.
 *
 * \addtogroup app_bringup
 * \{
 */

#ifndef APP_HTTP_H
#define APP_HTTP_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"

#if (ETH_CFG_ENABLE_TCP != 0)

/** \brief Milliseconds a connection may sit without a complete request. */
#define APP_HTTP_REQUEST_TIMEOUT_MS (3000UL)

/** \brief Milliseconds to wait for the client's FIN after the response. */
#define APP_HTTP_LINGER_MS          (3000UL)

/** \brief What the server has done since boot. */
typedef struct
{
    uint32_t accepted;      /**< Connections accepted.                    */
    uint32_t requests;      /**< Complete request lines parsed.           */
    uint32_t ok200;
    uint32_t notFound404;
    uint32_t bad400;
    uint32_t timeout408;
    uint32_t bodyOctets;    /**< Response octets queued.                  */
    uint32_t clientClosed;  /**< Client closed first, as intended.        */
    uint32_t lingerClosed;  /**< We closed because the client would not.  */
    uint32_t aborted;
    uint8_t  lastBad[40];   /**< Start of the last request answered 400.  */
} App_Http_StatsType;

/**
 * \brief Listen on \p port.
 * \return The result of \ref Eth_Tcp_Listen.
 */
Eth_ReturnType App_Http_Init(uint16_t port);

/** \brief Run the request and linger timers. Call from the main loop. */
void App_Http_Periodic(void);

/** \brief The server's counters. */
const App_Http_StatsType *App_Http_GetStats(void);

#endif /* ETH_CFG_ENABLE_TCP */

#endif /* APP_HTTP_H */

/** \} */
