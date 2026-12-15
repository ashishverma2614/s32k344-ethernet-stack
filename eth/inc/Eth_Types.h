/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * @file    Eth_Types.h
 * @brief   Common types for the Ethernet stack.
 *
 * Contains no MCU-specific and no vendor-specific content, so every layer
 * above the port may include it.
 *
 * MISRA C:2012 notes
 *  - Dir 4.6  : fixed-width types from stdint.h are used throughout; the
 *               basic types int/long never appear in an interface.
 *  - Rule 8.6 : every object declared here is defined in exactly one unit.
 */
#ifndef ETH_TYPES_H
#define ETH_TYPES_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/** Length of a MAC address in octets. */
#define ETH_MAC_ADDR_LEN            (6U)

/** Length of an Ethernet II header: destination, source, ethertype. */
#define ETH_HDR_LEN                 (14U)

/** Smallest legal Ethernet payload; shorter frames need padding. */
#define ETH_PAYLOAD_MIN             (46U)

/** Largest payload without jumbo or VLAN support. */
#define ETH_PAYLOAD_MAX             (1500U)

/** Largest frame the driver accepts or emits, excluding the FCS. */
#define ETH_FRAME_MAX               (ETH_HDR_LEN + ETH_PAYLOAD_MAX)

/** EtherType values used by this stack, host byte order. */
#define ETH_ETHERTYPE_IPV4          (0x0800U)
#define ETH_ETHERTYPE_ARP           (0x0806U)

/**
 * @brief Result of a stack operation.
 *
 * A single enumeration is used everywhere rather than per-module codes, so a
 * caller can propagate a failure without translating it.
 */
typedef enum
{
    ETH_OK = 0,             /**< Operation completed as requested.          */
    ETH_E_PARAM,            /**< A parameter was out of range or NULL.      */
    ETH_E_STATE,            /**< Not valid in the current driver state.     */
    ETH_E_TIMEOUT,          /**< Hardware did not respond in time.          */
    ETH_E_NO_BUFFER,        /**< No descriptor or buffer was available.     */
    ETH_E_NO_DATA,          /**< Nothing to receive.                        */
    ETH_E_TOO_LONG,         /**< Payload exceeds the configured maximum.    */
    ETH_E_NO_LINK,          /**< The PHY link is down.                      */
    ETH_E_HARDWARE,         /**< Hardware reported a fault.                 */
    ETH_E_NO_ROUTE          /**< Off-subnet destination and no gateway.     */
} Eth_ReturnType;

/** A MAC address. Wrapped in a struct so it cannot decay to a pointer. */
typedef struct
{
    uint8_t octet[ETH_MAC_ADDR_LEN];
} Eth_MacAddrType;

/** An IPv4 address in host byte order. */
typedef uint32_t Eth_Ipv4AddrType;

/** Link speed reported by the PHY. */
typedef enum
{
    ETH_SPEED_UNKNOWN = 0,
    ETH_SPEED_10_MBPS,
    ETH_SPEED_100_MBPS
} Eth_SpeedType;

/** Link duplex reported by the PHY. */
typedef enum
{
    ETH_DUPLEX_UNKNOWN = 0,
    ETH_DUPLEX_HALF,
    ETH_DUPLEX_FULL
} Eth_DuplexType;

/** Aggregate link state. */
typedef struct
{
    bool            up;
    Eth_SpeedType   speed;
    Eth_DuplexType  duplex;
} Eth_LinkStateType;

/** Media-independent interface variant between MAC and PHY. */
typedef enum
{
    ETH_MII_MODE_MII = 0,
    ETH_MII_MODE_RMII
} Eth_MiiModeType;

/**
 * @brief A borrowed view of a frame buffer.
 *
 * The stack never allocates. A buffer is owned by the driver and lent to the
 * caller for the duration of one call, which keeps ownership unambiguous and
 * satisfies the prohibition on dynamic memory.
 */
typedef struct
{
    uint8_t  *data;      /**< First octet of the frame (destination MAC).   */
    uint16_t  length;    /**< Valid octets in @c data, excluding the FCS.   */
    uint16_t  capacity;  /**< Octets available in @c data.                  */
} Eth_BufferType;

#endif /* ETH_TYPES_H */
