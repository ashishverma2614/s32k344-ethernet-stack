/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Port_Host.c
 * \brief   The port, on the PC: only what the protocol modules touch.
 *
 * \details
 * The protocol layer reaches the hardware through exactly one port
 * function, the millisecond clock. Everything else declared in Eth_Port.h
 * is the MAC driver's business, and the MAC driver is not built here.
 */

#include <time.h>

#include "Eth_Port.h"

uint32_t Eth_Port_GetTimeMs(void)
{
    return (uint32_t)((clock() * 1000L) / CLOCKS_PER_SEC);
}
