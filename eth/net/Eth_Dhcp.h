/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Dhcp.h
 * \brief   DHCP client, RFC 2131 and RFC 2132.
 *
 * \details
 * Obtains an address, mask, router and lease for this station from a DHCP
 * server on the segment, renews the lease, and gives the address up when
 * the lease ends or the server says so. Everything it learns is applied
 * through \ref Eth_Net_SetAddress, so the rest of the stack sees a
 * configured station and never a DHCP client.
 *
 * What is implemented:
 *  - DISCOVER / OFFER / REQUEST / ACK, with the BROADCAST flag set so the
 *    server's replies reach a station that has no address yet;
 *  - options 1 (subnet mask), 3 (router), 6 (DNS, recorded only), 12 (host
 *    name), 50, 51, 53, 54, 55, 58, 59, 61 (client identifier);
 *  - RENEWING at T1 by unicast to the server, REBINDING at T2 by broadcast,
 *    release of the address when the lease expires or a NAK arrives;
 *  - retransmission with exponential backoff, 1 s doubling to 16 s;
 *  - a fallback: if no lease has been obtained
 *    \ref ETH_CFG_DHCP_FALLBACK_MS after starting, the static configuration
 *    from Eth_Cfg.h is applied while the search continues. A lease that
 *    arrives later replaces it.
 *
 * What is not:
 *  - INIT-REBOOT (asking for the previous address after a restart) and
 *    RELEASE; the client always starts from DISCOVER;
 *  - option overloading of the sname and file fields;
 *  - randomised timers (RFC 2131 4.1 asks for +-1 s of jitter; there is no
 *    entropy source on this board and only one client on the segment).
 *
 * A link that goes down and comes back restarts the search; the address is
 * kept until the server answers, so a brief cable pull does not drop
 * connections unless the server hands out something different.
 *
 * \addtogroup eth_dhcp
 * \{
 */

#ifndef ETH_DHCP_H
#define ETH_DHCP_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"

#if (ETH_CFG_ENABLE_DHCP != 0)

#if (ETH_CFG_ENABLE_UDP == 0)
#error "DHCP needs UDP: set ETH_CFG_ENABLE_UDP to 1 or ETH_CFG_ENABLE_DHCP to 0"
#endif
#if (ETH_CFG_ENABLE_RX_INTERRUPT == 0)
#error "DHCP needs the millisecond time base that comes with ETH_CFG_ENABLE_RX_INTERRUPT"
#endif

/** \brief Where the client is, RFC 2131 figure 5, slightly flattened. */
typedef enum
{
    ETH_DHCP_OFF = 0,       /**< Not started, or link down.                 */
    ETH_DHCP_INIT,          /**< About to send DISCOVER.                    */
    ETH_DHCP_SELECTING,     /**< DISCOVER sent, waiting for an OFFER.       */
    ETH_DHCP_REQUESTING,    /**< REQUEST sent, waiting for ACK or NAK.      */
    ETH_DHCP_BOUND,         /**< Lease held.                                */
    ETH_DHCP_RENEWING,      /**< Past T1: asking the server, unicast.       */
    ETH_DHCP_REBINDING      /**< Past T2: asking anyone, broadcast.         */
} Eth_Dhcp_StateType;

/** \brief The client's view, for diagnostics. */
typedef struct
{
    Eth_Dhcp_StateType state;
    Eth_Ipv4AddrType   ip;             /**< Leased address, 0 if none.     */
    Eth_Ipv4AddrType   mask;
    Eth_Ipv4AddrType   gateway;
    Eth_Ipv4AddrType   server;         /**< Server identifier, option 54.  */
    Eth_Ipv4AddrType   dns;            /**< First DNS server offered, or 0.*/
    uint32_t           leaseS;         /**< Lease length, seconds.         */
    uint32_t           t1S;            /**< Renewal time, seconds.         */
    uint32_t           t2S;            /**< Rebinding time, seconds.       */
    uint32_t           leaseLeftS;     /**< Seconds of lease remaining.    */
    bool               fallbackActive; /**< Static configuration in use.   */
    uint32_t           discoverSent;
    uint32_t           requestSent;
    uint32_t           offersRx;
    uint32_t           acksRx;
    uint32_t           naksRx;
    uint32_t           ignoredRx;      /**< Wrong xid, chaddr, op or cookie.*/
} Eth_Dhcp_InfoType;

/**
 * \brief Start the client.
 *
 * \param[in] fallbackIp   Address to apply if no lease arrives in time.
 * \param[in] fallbackMask Its mask.
 * \param[in] fallbackGw   Its gateway, 0 for none.
 *
 * \details
 * Binds UDP port 68 (unbinding it first if a previous instance held it)
 * and puts the client in INIT. The station address is set to 0.0.0.0
 * until a lease or the fallback applies. Called by \ref Eth_Net_Init.
 */
void Eth_Dhcp_Init(Eth_Ipv4AddrType fallbackIp,
                   Eth_Ipv4AddrType fallbackMask,
                   Eth_Ipv4AddrType fallbackGw);

/**
 * \brief Run the timers. Called from \ref Eth_Net_MainFunction.
 * \param[in] linkUp Whether the PHY reports a link. Nothing is sent
 *                   without one; a link that returns restarts the search.
 */
void Eth_Dhcp_MainFunction(bool linkUp);

/** \brief Copy out the client's state and counters. */
void Eth_Dhcp_GetInfo(Eth_Dhcp_InfoType *info);

#if (ETH_CFG_DHCP_SELFTEST != 0)
/**
 * \brief Tier D1 of the test plan: message construction and the state
 *        machine, against synthetic OFFER, ACK and NAK, with the clock
 *        injected. Needs no cable and sends nothing.
 *
 * \param[out] failedCase 0 on success, else the number of the first case
 *                        that failed.
 * \return ETH_OK, or ETH_E_HARDWARE with \p failedCase set.
 *
 * \details
 * Leaves the client re-initialised in INIT with the fallback it was given,
 * and the station address as it found it.
 */
Eth_ReturnType Eth_Dhcp_SelfTest(uint32_t *failedCase);
#endif

#endif /* ETH_CFG_ENABLE_DHCP */

#endif /* ETH_DHCP_H */

/** \} */
