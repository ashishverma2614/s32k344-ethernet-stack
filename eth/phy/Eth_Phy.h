/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * @file    Eth_Phy.h
 * @brief   PHY abstraction.
 *
 * A PHY driver is a constant table of function pointers. Supporting a
 * different transceiver means adding one translation unit that exports such
 * a table; nothing else in the stack is aware of which PHY is fitted.
 *
 * Function pointers are used deliberately even though only one PHY is linked
 * in a typical build. The alternative - conditional compilation scattered
 * through the driver - is what makes stacks hard to retarget, and the cost
 * here is one indirect call per link poll.
 */
#ifndef ETH_PHY_H
#define ETH_PHY_H

#include "Eth_Types.h"

/**
 * @brief Read a clause-22 PHY register.
 *
 * Supplied by the MAC layer, since MDIO is driven by MAC registers. Passed
 * to the PHY driver so that the PHY code contains no MAC dependency.
 */
typedef Eth_ReturnType (*Eth_PhyReadFn)(uint8_t phyAddr,
                                        uint8_t reg,
                                        uint16_t *value);

/** @brief Write a clause-22 PHY register. */
typedef Eth_ReturnType (*Eth_PhyWriteFn)(uint8_t phyAddr,
                                         uint8_t reg,
                                         uint16_t value);

/** @brief MDIO accessors handed to a PHY driver. */
typedef struct
{
    Eth_PhyReadFn  read;
    Eth_PhyWriteFn write;
} Eth_PhyMdioType;

/**
 * @brief Operations every PHY driver provides.
 */
typedef struct
{
    /** Human-readable name, for diagnostics only. */
    const char *name;

    /**
     * Confirm the identity registers match this driver.
     * @return ETH_OK when the device is recognised.
     */
    Eth_ReturnType (*probe)(const Eth_PhyMdioType *mdio, uint8_t phyAddr);

    /** Place the PHY in a known state and start auto-negotiation. */
    Eth_ReturnType (*init)(const Eth_PhyMdioType *mdio, uint8_t phyAddr);

    /** Read current link state. Must not block. */
    Eth_ReturnType (*getLinkState)(const Eth_PhyMdioType *mdio,
                                   uint8_t phyAddr,
                                   Eth_LinkStateType *state);

    /**
     * @brief Put the transceiver into or out of internal loopback.
     *
     * With loopback engaged the PHY returns transmitted data to the receive
     * path inside itself, so a frame must still cross every MII/RMII pin in
     * both directions. That makes it the only self-test that exercises the
     * pin multiplexing and the reference clock - a MAC-internal loopback
     * turns around upstream of the pads and cannot detect a fault there.
     *
     * Implementations must force a fixed speed and duplex and disable
     * auto-negotiation while looped, since there is no link partner, and
     * must restore negotiation when released.
     *
     * @param[in] enable true to engage loopback, false to restore normal
     *                   operation and restart auto-negotiation.
     * @return ETH_OK when the transceiver accepted the change.
     */
    Eth_ReturnType (*setLoopback)(const Eth_PhyMdioType *mdio,
                                  uint8_t phyAddr,
                                  bool enable);
} Eth_PhyDriverType;

/** The KSZ8091 driver, defined in Eth_Phy_Ksz8091.c. */
extern const Eth_PhyDriverType Eth_PhyDriver_Ksz8091;

#endif /* ETH_PHY_H */
