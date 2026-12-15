/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Mac_Host.c
 * \brief   The MAC, on the PC: a buffer to lend and a place for frames to go.
 *
 * \details
 * Eth_Net.c sends through two functions of the MAC. Here one lends a
 * static buffer and the other counts the frame and forgets it. The self
 * tests run with their emitters in capture mode, so almost nothing arrives
 * here; what does is the UDP self test's replies, which it never inspects.
 */

#include "Eth_Mac_Eqos.h"

static uint8_t  Eth_MacHostBuf[ETH_CFG_BUFFER_SIZE];
static bool     Eth_MacHostLent;
static uint32_t Eth_MacHostSent;

Eth_ReturnType Eth_Mac_ProvideTxBuffer(Eth_BufferType *buf)
{
    Eth_ReturnType ret;

    if (buf == NULL)
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_MacHostLent)
    {
        ret = ETH_E_NO_BUFFER;
    }
    else
    {
        buf->data     = Eth_MacHostBuf;
        buf->length   = 0U;
        buf->capacity = (uint16_t)ETH_CFG_BUFFER_SIZE;
        Eth_MacHostLent = true;
        ret = ETH_OK;
    }

    return ret;
}

Eth_ReturnType Eth_Mac_Transmit(Eth_BufferType *buf, uint16_t length)
{
    Eth_ReturnType ret;

    if ((buf == NULL) || (buf->data != Eth_MacHostBuf) || (length > (uint16_t)ETH_CFG_BUFFER_SIZE))
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        Eth_MacHostLent = false;
        Eth_MacHostSent++;
        buf->data     = NULL;
        buf->length   = 0U;
        buf->capacity = 0U;
        ret = ETH_OK;
    }

    return ret;
}

uint32_t Eth_MacHost_FramesSent(void)
{
    return Eth_MacHostSent;
}
