/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    host_main.c
 * \brief   Tier 4: the protocol self tests, on the PC.
 *
 * \details
 * The same Eth_Udp.c, Eth_Tcp.c and Eth_Dhcp.c as the board's, unchanged,
 * against a MAC that swallows frames and a clock from the C library. Exit
 * status is the number of suites that failed, so a build script can gate
 * on it. This proves the protocol logic; the port, the MAC and the
 * interrupt are the board's to prove.
 */

#include <stdio.h>

#include "Eth_Net.h"
#include "Eth_Udp.h"
#include "Eth_Tcp.h"
#include "Eth_Dhcp.h"

uint32_t Eth_MacHost_FramesSent(void);

static int Report(const char *name, Eth_ReturnType r, uint32_t failedCase)
{
    if (r == ETH_OK)
    {
        printf("%-5s self test: pass\n", name);
        return 0;
    }
    printf("%-5s self test: FAIL at case %lu (result %d)\n", name, (unsigned long)failedCase, (int)r);
    return 1;
}

int main(void)
{
    Eth_MacAddrType mac = { { 0x02U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U } };
    uint32_t        failedCase;
    int             failures = 0;
    Eth_ReturnType  r;

    r = Eth_Net_Init(&mac, (Eth_Ipv4AddrType)ETH_CFG_IPV4_ADDR);
    if (r != ETH_OK)
    {
        printf("Eth_Net_Init failed: %d\n", (int)r);
        return 1;
    }
#if (ETH_CFG_ENABLE_DHCP != 0)
    /* On the board the client starts unconfigured; here the station needs
     * an address for the pseudo-header checksums, as the fallback gives. */
    (void)Eth_Net_SetAddress((Eth_Ipv4AddrType)ETH_CFG_IPV4_ADDR, (Eth_Ipv4AddrType)ETH_CFG_IPV4_NETMASK, 0UL);
#endif

#if (ETH_CFG_UDP_SELFTEST != 0)
    failedCase = 0UL;
    r = Eth_Udp_SelfTest(&failedCase);       /* Before Report: argument order is unspecified. */
    failures += Report("UDP", r, failedCase);
#endif
#if (ETH_CFG_TCP_SELFTEST != 0)
    failedCase = 0UL;
    r = Eth_Tcp_SelfTest(&failedCase);       /* Before Report: argument order is unspecified. */
    failures += Report("TCP", r, failedCase);
#endif
#if (ETH_CFG_ENABLE_DHCP != 0) && (ETH_CFG_DHCP_SELFTEST != 0)
    failedCase = 0UL;
    r = Eth_Dhcp_SelfTest(&failedCase);       /* Before Report: argument order is unspecified. */
    failures += Report("DHCP", r, failedCase);
#endif

    printf("frames handed to the host MAC: %lu\n", (unsigned long)Eth_MacHost_FramesSent());
    printf("%s\n", (failures == 0) ? "ALL PASS" : "FAILURES");

    return failures;
}
