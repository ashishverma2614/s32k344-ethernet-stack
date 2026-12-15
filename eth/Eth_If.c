/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_If.c
 * \brief   Implementation of the Ethernet stack facade.
 *
 * \details
 * This translation unit is the integration point, and it is the only one in
 * the stack that is allowed to be. The MAC driver names no device, the port
 * names no PHY, the PHY driver names no MAC, and none of them knows which
 * protocols are enabled. Something has to know all four, and concentrating
 * that knowledge in one small file - rather than sprinkling conditional
 * compilation through the drivers - is what keeps the drivers retargetable.
 *
 * \par What is concentrated here
 * - The initialisation order, and why each step precedes the next.
 * - The identity of the fitted PHY driver and its MDIO address.
 * - The link cache and the policy for refreshing it.
 * - The receive drain loop and the hand-off to the protocol layer.
 * - The loopback self test.
 *
 * \par State model
 * \verbatim
 *   UNINIT --Eth_Init--> INIT --Eth_Start--> RUNNING
 *      ^                   |                    |
 *      +----- failure -----+                    |
 *      +--------------- Eth_Init ---------------+
 * \endverbatim
 * A failed \ref Eth_Init leaves the state at UNINIT rather than somewhere in
 * between, so a half-initialised stack can never be started.
 *
 * \note MISRA C:2012 - no dynamic memory (Rule 21.3), no recursion
 *       (Rule 17.2), every file-scope object and helper is static
 *       (Rule 8.7/8.9), and every loop in this file has a fixed bound.
 */

#include "Eth_If.h"
#include "Eth_Types.h"
#include "Eth_Cfg.h"
#include "Eth_Port.h"
#include "Eth_Phy.h"
#include "Eth_Mac_Eqos.h"

/*
 * Board wiring. The facade is deliberately board-aware - it is the layer
 * that decides which PHY is fitted and where it answers - so including the
 * board header here is not a layering violation, it is the point of the
 * layer. Nothing below this file includes it except the port.
 */
#include "Eth_Board.h"

/**
 * \addtogroup eth_if
 * \{
 */

/* ---------------------------------------------------------------------- */
/* Protocol layer binding                                                  */
/* ---------------------------------------------------------------------- */

/**
 * \brief Compile the protocol layer into the facade.
 *
 * \details
 * Defined to 0 on the compiler command line, the facade builds and runs
 * without the protocol layer at all: \ref Eth_Init still brings the hardware
 * up and \ref Eth_SelfTestLoopback still runs. That is exactly the
 * configuration Tier 0 of doc/TEST_PLAN.md needs - no cable, no ARP, no
 * ICMP - and it means the driver can be proven before the protocol code
 * exists or while it is being changed.
 */
#ifndef ETH_IF_ENABLE_NET
#define ETH_IF_ENABLE_NET       (1)
#endif

#if (ETH_IF_ENABLE_NET != 0)

#include "Eth_Net.h"

/**
 * \brief Initialise the protocol layer.
 *
 * \details
 * MISRA deviation: Dir 4.9 (function-like macro where a function would do).
 * The indirection exists so that the two points where this file touches the
 * protocol layer are adjacent and overridable from the build, rather than
 * buried in the middle of the initialisation sequence and the receive loop.
 * Retargeting to a different protocol layer is then a pair of -D options.
 */
#ifndef ETH_IF_NET_INIT
#define ETH_IF_NET_INIT()           Eth_Net_Init(&Eth_If_StationAddr,         \
                                                 (Eth_Ipv4AddrType)ETH_CFG_IPV4_ADDR)
#endif

/**
 * \brief Hand one received frame to the protocol layer.
 *
 * \param[in] bufPtr Pointer to the \ref Eth_BufferType describing the frame.
 *
 * MISRA deviation: Dir 4.9, as for #ETH_IF_NET_INIT. \p bufPtr is
 * parenthesised at every use so that any argument expression is safe.
 */
#ifndef ETH_IF_NET_RX
#define ETH_IF_NET_RX(bufPtr)       Eth_Net_HandleFrame(bufPtr)
#define ETH_IF_NET_PERIODIC(up)  Eth_Net_MainFunction(up)
#endif

#else /* protocol layer compiled out */

#define ETH_IF_NET_INIT()           (ETH_OK)
#define ETH_IF_NET_RX(bufPtr)       (ETH_OK)

#endif /* ETH_IF_ENABLE_NET */

/* ---------------------------------------------------------------------- */
/* Fitted hardware                                                         */
/* ---------------------------------------------------------------------- */

/**
 * \brief The PHY driver linked into this build.
 *
 * \details
 * Overridable so a board with a different transceiver needs no source edit,
 * only a different -D and a different PHY translation unit in the link.
 */
#ifndef ETH_IF_PHY_DRIVER
#define ETH_IF_PHY_DRIVER           (&Eth_PhyDriver_Ksz8091)
#endif

/**
 * \brief MDIO address the PHY answers at.
 *
 * \details
 * Taken from Eth_Board.h rather than restated, because it is a consequence
 * of a strap resistor on the board and there must be exactly one place that
 * records it. On this board PHYAD is strapped low, giving address 0 - which
 * is also the KSZ8091 broadcast address, harmless with a single PHY on the
 * bus but worth knowing when reading a bus scan: a healthy scan answers at 0
 * and nowhere else, while a floating MDIO bus answers everywhere.
 */
#define ETH_IF_PHY_ADDR             ((uint8_t)ETH_PHY_ADDR)

/**
 * \brief Interface variant between MAC and PHY on this board.
 *
 * \details
 * RMII, selected outside the EMAC in SoC glue. Wrong, and the link comes up
 * and no data moves.
 */
#define ETH_IF_MII_MODE             (ETH_MII_MODE_RMII)

/* ---------------------------------------------------------------------- */
/* Tuning                                                                  */
/* ---------------------------------------------------------------------- */

/**
 * \brief Calls to \ref Eth_MainFunction between PHY link polls.
 *
 * \details
 * The unit is main-loop passes, not time, because the facade owns no timer -
 * the application's loop period sets the wall-clock rate. An MDIO read is 32
 * bits at an MDC capped by clause 22 at 2.5 MHz, so roughly 13 microseconds
 * of pure spinning, and the link poll reads two registers. Doing that on
 * every pass would make the loop spend more time asking the PHY a question
 * whose answer changes once a minute than emptying the receive ring, which
 * is what starves the ring.
 *
 * A power of two so the modulo folds into a mask.
 */
#define ETH_IF_LINK_POLL_DIVISOR    (256U)

/**
 * \brief Receive buffers drained per \ref Eth_MainFunction call.
 *
 * \details
 * The whole ring, and no more. Draining the whole ring means a burst is not
 * left half-processed until the next pass; bounding it at the ring length
 * means a hostile flood cannot hold the loop inside the drain forever and
 * starve the link poll. There is nothing left to fetch beyond this many
 * anyway, since the DMA can only have filled as many buffers as exist.
 */
#define ETH_IF_RX_BUDGET            (ETH_CFG_RX_RING_LEN)

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
/**
 * \brief Time base reading at the last PHY link poll.
 *
 * \details
 * Interrupt mode cannot count main-loop passes to decide when to poll the
 * PHY, because on a quiet segment there are no passes - the core is asleep.
 * It measures real time instead, so a cable pulled while nothing is
 * arriving is still noticed within ETH_CFG_LINK_POLL_MS.
 *
 * Compared by unsigned subtraction, never by magnitude, so the counter's
 * 49.7-day wrap costs at most one early poll.
 */
static uint32_t Eth_If_LastLinkPollMs = 0UL;
#endif

/** \brief Speed assumed when the PHY has not reported one yet. */
#define ETH_IF_DEFAULT_SPEED        (ETH_SPEED_100_MBPS)

/** \brief Duplex assumed when the PHY has not reported one yet. */
#define ETH_IF_DEFAULT_DUPLEX       (ETH_DUPLEX_FULL)

/* ---------------------------------------------------------------------- */
/* Loopback self test                                                      */
/* ---------------------------------------------------------------------- */

/**
 * \brief EtherType carried by the self-test frame.
 *
 * \details
 * 0x88B5 is reserved by IEEE 802 for local experimental use, so it can never
 * collide with a real protocol and the protocol layer will never be asked to
 * parse one of these by accident.
 */
#define ETH_IF_TEST_ETHERTYPE       (0x88B5U)

/**
 * \brief Payload octets in the self-test frame.
 *
 * \details
 * The Ethernet minimum. Together with the 14-octet header this makes a
 * 60-octet frame, which the MAC transmits unchanged. A shorter frame would
 * be padded by the MAC to 60 and the received length would then not equal
 * the transmitted length, so the comparison could not be exact and the test
 * would have to guess where the real data ended.
 */
#define ETH_IF_TEST_PAYLOAD_LEN     (ETH_PAYLOAD_MIN)

/** \brief Total length of the self-test frame, excluding the FCS. */
#define ETH_IF_TEST_FRAME_LEN       ((uint16_t)(ETH_HDR_LEN +                \
                                                ETH_IF_TEST_PAYLOAD_LEN))

/** \brief Offset of the EtherType field within an Ethernet II header. */
#define ETH_IF_TYPE_OFFSET          ((uint16_t)(ETH_MAC_ADDR_LEN * 2U))

/** \brief Arbitrary non-trivial seed for the self-test payload pattern. */
#define ETH_IF_TEST_PATTERN_SEED    (0x5AU)

/**
 * \brief Expected payload octet at index \p i.
 *
 * \param[in] i Payload index, 0 .. #ETH_IF_TEST_PAYLOAD_LEN - 1.
 *
 * \details
 * Position-dependent on purpose. A constant fill would pass even if the
 * receive path handed back a buffer that was shifted, duplicated or left
 * over from a previous frame; exclusive-or with the index makes every octet
 * unique to its position, so any of those faults shows up as a mismatch.
 *
 * MISRA deviation: Dir 4.9 (function-like macro). It is used both to build
 * the frame and to check it, and defining the pattern in exactly one place
 * is what stops the two drifting apart - which would turn the test into one
 * that always passes.
 */
#define ETH_IF_TEST_BYTE(i)         ((uint8_t)(ETH_IF_TEST_PATTERN_SEED ^    \
                                               (uint8_t)(i)))

/**
 * \brief Microseconds between polls while waiting for the looped frame.
 */
#define ETH_IF_LOOPBACK_POLL_US     (100UL)

/**
 * \brief Polls before the loopback wait is declared a timeout.
 *
 * \details
 * 100 polls of 100 microseconds is 10 milliseconds. A 60-octet frame takes
 * 4.8 microseconds of wire time at 100 Mbit/s and internal loopback does not
 * even pay that, so the margin is three orders of magnitude - long enough
 * that a timeout means the datapath is broken, not merely slow.
 */
#define ETH_IF_LOOPBACK_POLL_LIMIT  (100UL)

/**
 * \brief Receive buffers discarded before the loopback test runs.
 *
 * \details
 * One ring's worth: that is the most that can be waiting. Draining first
 * stops a frame that arrived from the wire earlier being mistaken for the
 * looped test frame, which would report a content mismatch on a datapath
 * that is actually working.
 */
#define ETH_IF_PURGE_LIMIT          (ETH_CFG_RX_RING_LEN)

/* ---------------------------------------------------------------------- */
/* Internal state                                                          */
/* ---------------------------------------------------------------------- */

/**
 * \brief Lifecycle of the facade.
 */
typedef enum
{
    ETH_IF_STATE_UNINIT = 0,    /**< Nothing has been configured.           */
    ETH_IF_STATE_INIT,          /**< Configured, datapath disabled.         */
    ETH_IF_STATE_RUNNING        /**< Datapath enabled.                      */
} Eth_If_StateType;

/** \brief Current lifecycle state. */
static Eth_If_StateType Eth_If_State = ETH_IF_STATE_UNINIT;

/**
 * \brief Last link state read from the PHY.
 *
 * \details
 * Cached rather than fetched on demand so that a status LED, a diagnostic
 * block or a protocol decision can ask for it at any rate without adding
 * MDIO traffic to the receive path.
 */
static Eth_LinkStateType Eth_If_Link;

/** \brief Passes since the last PHY link poll. See #ETH_IF_LINK_POLL_DIVISOR. */
static uint32_t Eth_If_PollCount = 0UL;

/** \brief The PHY driver in use, resolved at compile time. */
static const Eth_PhyDriverType *const Eth_If_Phy = ETH_IF_PHY_DRIVER;

/**
 * \brief Station MAC address, assembled from Eth_Cfg.h.
 *
 * \details
 * Held here rather than rebuilt at each use so that there is one object to
 * inspect in a debugger when the board is not being addressed as expected.
 */
static const Eth_MacAddrType Eth_If_StationAddr =
{
    {
        (uint8_t)ETH_CFG_MAC_ADDR_0,
        (uint8_t)ETH_CFG_MAC_ADDR_1,
        (uint8_t)ETH_CFG_MAC_ADDR_2,
        (uint8_t)ETH_CFG_MAC_ADDR_3,
        (uint8_t)ETH_CFG_MAC_ADDR_4,
        (uint8_t)ETH_CFG_MAC_ADDR_5
    }
};

/* ---------------------------------------------------------------------- */
/* Internal helpers                                                        */
/* ---------------------------------------------------------------------- */

static void           Eth_If_ClearLink(void);
static bool           Eth_If_LinkEqual(const Eth_LinkStateType *a,
                                       const Eth_LinkStateType *b);
static Eth_ReturnType Eth_If_ApplyLinkParams(void);
static Eth_ReturnType Eth_If_RefreshLink(bool *changed);
static Eth_ReturnType Eth_If_ResetPhy(void);
static void           Eth_If_DrainRx(uint32_t budget, bool dispatch);
static void           Eth_If_BuildTestFrame(uint8_t *frame);
static bool           Eth_If_CheckTestFrame(const uint8_t *frame,
                                            uint16_t length);
static Eth_ReturnType Eth_If_LoopbackExchange(void);

/**
 * \brief Reset the link cache to "down, nothing known".
 *
 * \details
 * Used whenever the PHY state stops being trustworthy - at initialisation,
 * and after a failed MDIO read - so that a stale "up at 100 full" can never
 * outlive the evidence for it.
 */
static void Eth_If_ClearLink(void)
{
    Eth_If_Link.up     = false;
    Eth_If_Link.speed  = ETH_SPEED_UNKNOWN;
    Eth_If_Link.duplex = ETH_DUPLEX_UNKNOWN;
}

/**
 * \brief Compare two link states field by field.
 *
 * \param[in] a First state.
 * \param[in] b Second state.
 *
 * \return true when every field matches.
 *
 * \note Written out rather than done with a memcmp, because padding inside
 *       the structure is not guaranteed to be initialised and comparing it
 *       would produce spurious "link changed" events.
 */
static bool Eth_If_LinkEqual(const Eth_LinkStateType *a,
                             const Eth_LinkStateType *b)
{
    return ((a->up == b->up) &&
            (a->speed == b->speed) &&
            (a->duplex == b->duplex));
}

/**
 * \brief Push the cached speed and duplex into the MAC.
 *
 * \details
 * The DWC_EQOS cannot observe the line rate. In RMII the reference clock is
 * 50 MHz whether the link is 10 or 100 Mbit/s, and the difference is carried
 * by repeating each di-bit ten times; MAC_CONFIGURATION.FES and .DM are the
 * only place the negotiated result exists. Leaving them wrong gives a link
 * that is up and a transmit path that emits nothing but errors.
 *
 * When the link is down, or the PHY has not resolved a mode yet, the MAC is
 * put into 100 Mbit/s full duplex. That is a defined state rather than a
 * guess: it matches the controller's own reset default and it is what
 * MAC-internal loopback requires, so the no-cable self test works before any
 * link has ever existed.
 *
 * \return Result from \ref Eth_Mac_SetLinkParams.
 */
static Eth_ReturnType Eth_If_ApplyLinkParams(void)
{
    Eth_SpeedType  speed  = Eth_If_Link.speed;
    Eth_DuplexType duplex = Eth_If_Link.duplex;

    if ((!Eth_If_Link.up) ||
        (speed == ETH_SPEED_UNKNOWN) ||
        (duplex == ETH_DUPLEX_UNKNOWN))
    {
        speed  = ETH_IF_DEFAULT_SPEED;
        duplex = ETH_IF_DEFAULT_DUPLEX;
    }

    return Eth_Mac_SetLinkParams(speed, duplex);
}

/**
 * \brief Read the link state from the PHY into the cache.
 *
 * \param[out] changed Set true when the new state differs from the cached
 *                     one. Always written.
 *
 * \return Result of the MDIO exchange.
 * \retval ETH_OK        Cache updated.
 * \retval ETH_E_TIMEOUT MDIO did not respond; the cache is forced to "down"
 *                       because a PHY that cannot be read cannot be trusted
 *                       to still be up.
 */
static Eth_ReturnType Eth_If_RefreshLink(bool *changed)
{
    Eth_LinkStateType fresh;
    Eth_ReturnType    result;

    *changed = false;

    result = Eth_If_Phy->getLinkState(&Eth_Mac_MdioOps, ETH_IF_PHY_ADDR,
                                      &fresh);
    if (result == ETH_OK)
    {
        if (!Eth_If_LinkEqual(&fresh, &Eth_If_Link))
        {
            Eth_If_Link = fresh;
            *changed    = true;
        }
    }
    else
    {
        if (Eth_If_Link.up)
        {
            *changed = true;
        }
        Eth_If_ClearLink();
    }

    return result;
}

/**
 * \brief Drive the PHY reset line through its documented pulse.
 *
 * \details
 * Asserted first even though the part has just come out of power-on reset.
 * A warm reset of the MCU does not reset the PHY - the PHY sees a
 * free-running 50 MHz oscillator and a reset line that stayed high - so
 * without an explicit assertion here, a debugger-initiated restart would
 * leave the PHY carrying whatever configuration the previous run left in it.
 *
 * The two delays are datasheet minima, not guesses: #ETH_CFG_PHY_RESET_HOLD_US
 * is the assertion width the KSZ8091 requires, and
 * #ETH_CFG_PHY_RESET_WAIT_US is the settling time before SMI accesses are
 * reliable. Undershooting either produces a part that answers on some boards
 * and not others.
 *
 * \return ETH_OK. The reset line is a GPIO with nothing to report; the
 *         result type exists so the caller's sequence reads uniformly.
 */
static Eth_ReturnType Eth_If_ResetPhy(void)
{
    Eth_Port_SetPhyReset(true);
    Eth_Port_DelayUs((uint32_t)ETH_CFG_PHY_RESET_HOLD_US);

    Eth_Port_SetPhyReset(false);
    Eth_Port_DelayUs((uint32_t)ETH_CFG_PHY_RESET_WAIT_US);

    return ETH_OK;
}

/**
 * \brief Take frames off the receive ring.
 *
 * \param[in] budget   Maximum frames to take. Bounds the loop.
 * \param[in] dispatch true to hand each frame to the protocol layer, false
 *                     to discard it.
 *
 * \details
 * Every buffer taken is released before the next is fetched, including when
 * the protocol layer rejects the frame. A frame nobody understands is still
 * not a reason to keep a descriptor away from the DMA: hold enough of them
 * and the ring starves, the controller reports "receive buffer unavailable",
 * and reception stops while the wire is visibly busy.
 *
 * The discard mode exists for the loopback self test, which must start from
 * an empty ring so that traffic which arrived earlier cannot be mistaken for
 * the test frame.
 */
static void Eth_If_DrainRx(uint32_t budget, bool dispatch)
{
    Eth_BufferType rx;
    uint32_t       taken;

    for (taken = 0UL; taken < budget; taken++)
    {
        if (Eth_Mac_Receive(&rx) != ETH_OK)
        {
            break;
        }

        if (dispatch)
        {
            /* The protocol layer's verdict is not this layer's business.
             * An unhandled EtherType is normal on any real segment. */
            (void)ETH_IF_NET_RX(&rx);
        }

        (void)Eth_Mac_ReleaseRxBuffer(&rx);
    }
}

/**
 * \brief Fill a transmit buffer with the self-test frame.
 *
 * \param[out] frame Buffer of at least #ETH_IF_TEST_FRAME_LEN octets.
 *
 * \details
 * Destination and source are both the station address. Destination matters:
 * MAC loopback happens after the transmit path but before the receive
 * filter, so a frame addressed anywhere else is discarded by the filter and
 * the test fails in a way that looks exactly like a dead datapath. Using the
 * station address has a second benefit - it means a station address that was
 * programmed byte-swapped into the filter is caught by this test rather than
 * by a puzzling absence of traffic on the wire a day later.
 */
static void Eth_If_BuildTestFrame(uint8_t *frame)
{
    uint16_t i;

    for (i = 0U; i < (uint16_t)ETH_MAC_ADDR_LEN; i++)
    {
        frame[i] = Eth_If_StationAddr.octet[i];
        frame[(uint16_t)ETH_MAC_ADDR_LEN + i] = Eth_If_StationAddr.octet[i];
    }

    /* EtherType is transmitted most significant octet first. */
    frame[ETH_IF_TYPE_OFFSET]      = (uint8_t)(ETH_IF_TEST_ETHERTYPE >> 8);
    frame[ETH_IF_TYPE_OFFSET + 1U] = (uint8_t)(ETH_IF_TEST_ETHERTYPE & 0xFFU);

    for (i = 0U; i < (uint16_t)ETH_IF_TEST_PAYLOAD_LEN; i++)
    {
        frame[(uint16_t)ETH_HDR_LEN + i] = ETH_IF_TEST_BYTE(i);
    }
}

/**
 * \brief Verify a received frame against the self-test pattern.
 *
 * \param[in] frame  Received octets.
 * \param[in] length Received length, FCS already removed.
 *
 * \return true when the frame is byte-for-byte what was sent.
 *
 * \note The length is checked first and exactly. The MAC pads frames below
 *       60 octets, so a mismatch here means either the driver reported the
 *       wrong length or it handed back a different frame entirely - both
 *       worth failing on rather than comparing a prefix and calling it a
 *       pass.
 */
static bool Eth_If_CheckTestFrame(const uint8_t *frame, uint16_t length)
{
    bool     ok = true;
    uint16_t i;

    if (length != ETH_IF_TEST_FRAME_LEN)
    {
        ok = false;
    }
    else
    {
        for (i = 0U; i < (uint16_t)ETH_MAC_ADDR_LEN; i++)
        {
            if ((frame[i] != Eth_If_StationAddr.octet[i]) ||
                (frame[(uint16_t)ETH_MAC_ADDR_LEN + i] !=
                     Eth_If_StationAddr.octet[i]))
            {
                ok = false;
            }
        }

        if (frame[ETH_IF_TYPE_OFFSET] !=
                (uint8_t)(ETH_IF_TEST_ETHERTYPE >> 8))
        {
            ok = false;
        }
        if (frame[ETH_IF_TYPE_OFFSET + 1U] !=
                (uint8_t)(ETH_IF_TEST_ETHERTYPE & 0xFFU))
        {
            ok = false;
        }

        for (i = 0U; i < (uint16_t)ETH_IF_TEST_PAYLOAD_LEN; i++)
        {
            if (frame[(uint16_t)ETH_HDR_LEN + i] != ETH_IF_TEST_BYTE(i))
            {
                ok = false;
            }
        }
    }

    return ok;
}

/**
 * \brief Send the test frame and wait for it to come back.
 *
 * \details
 * Split out of \ref Eth_SelfTestLoopback so that the caller can guarantee
 * loopback is switched off again on every path, including the failing ones,
 * without repeating the restore in five places.
 *
 * \return The verdict; see \ref Eth_SelfTestLoopback for what each code
 *         points at.
 *
 * \pre MAC loopback is already enabled.
 */
static Eth_ReturnType Eth_If_LoopbackExchange(void)
{
    Eth_BufferType tx;
    Eth_BufferType rx;
    Eth_ReturnType result;
    uint32_t       poll;
    bool           received = false;

    /* Start from an empty ring - see ETH_IF_PURGE_LIMIT. */
    Eth_If_DrainRx((uint32_t)ETH_IF_PURGE_LIMIT, false);

    result = Eth_Mac_ProvideTxBuffer(&tx);
    if (result == ETH_OK)
    {
        Eth_If_BuildTestFrame(tx.data);
        result = Eth_Mac_Transmit(&tx, ETH_IF_TEST_FRAME_LEN);
    }

    if (result == ETH_OK)
    {
        for (poll = 0UL; poll < ETH_IF_LOOPBACK_POLL_LIMIT; poll++)
        {
            if (Eth_Mac_Receive(&rx) == ETH_OK)
            {
                received = true;
                break;
            }
            Eth_Port_DelayUs((uint32_t)ETH_IF_LOOPBACK_POLL_US);
        }

        if (!received)
        {
            /* The descriptor was accepted but nothing arrived: the fault is
             * in the ring mechanics, not in the frame contents. */
            result = ETH_E_TIMEOUT;
        }
        else
        {
            if (!Eth_If_CheckTestFrame(rx.data, rx.length))
            {
                /* A frame came back and it is the wrong one. That is a
                 * different fault from silence - buffer addressing or a
                 * stale cache line rather than ownership. */
                result = ETH_E_HARDWARE;
            }
            (void)Eth_Mac_ReleaseRxBuffer(&rx);
        }
    }

    return result;
}

/* ---------------------------------------------------------------------- */
/* Public interface                                                        */
/*                                                                         */
/* Every function below is documented once, at its declaration in          */
/* Eth_If.h, and carries no comment block here. Doxygen already merges the */
/* declaration's documentation into the definition, so a \copydoc at the   */
/* definition names the very entity being documented and is a cycle: the   */
/* tool reports a recursive @copydoc relation and then duplicates every    */
/* \param and \retval it did manage to copy. The rest of the stack follows */
/* the same rule, so the header is the single place a caller reads.        */
/* ---------------------------------------------------------------------- */

Eth_ReturnType Eth_Init(void)
{
    Eth_ReturnType result;
    bool           changed;

    /* Drop to UNINIT up front. If any step below fails, the stack must not
     * be startable, and it must not be left claiming a link it no longer
     * has. */
    Eth_If_State     = ETH_IF_STATE_UNINIT;
    Eth_If_PollCount = 0UL;
    Eth_If_ClearLink();

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
    /* Mask the receive vector before anything else is touched. On a first
     * call this does nothing - the contract requires it to be idempotent and
     * safe from a state in which the interrupt was never enabled. On a
     * SECOND call it is what stops the handler running against descriptor
     * rings that the re-initialisation below is in the middle of tearing
     * down and rebuilding, a window in which the ring base registers briefly
     * address nothing valid. Eth_Start() unmasks it again once the rings
     * exist. */
    Eth_Port_DisableRxInterrupt();
#endif

    /* 1. Clocks. Nothing else can even be read back until this succeeds:
     *    MAC registers return zero, or the bus hangs. */
    result = Eth_Port_EnableMacClock();

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
    /* 1b. The millisecond time base, as early as it can be: it needs only
     *     the core clock, which step 1 has just proved, and everything after
     *     this point is entitled to measure an interval against it. It also
     *     routes the receive vector - but leaves it masked, so that nothing
     *     can be delivered until Eth_Start has armed the rings the handler
     *     would touch. */
    if (result == ETH_OK)
    {
        result = Eth_Port_InitTimeBase();
    }
#endif

    /* 2. Pads, with the receive group as inputs. This MUST precede the PHY
     *    leaving reset. The KSZ8091 latches PHYAD and PME_EN from the pins
     *    it shares with CRS_DV and RXER at the instant reset is released; if
     *    the MAC is driving them then, the PHY comes up at an address nobody
     *    is scanning and the symptom is identical to a dead MDIO bus. */
    if (result == ETH_OK)
    {
        result = Eth_Port_ConfigurePins();
    }

    /* 3. Interface mode. The DWC_EQOS has no MII/RMII bit; the choice lives
     *    in SoC glue outside the MAC. Wrong, and the link negotiates, the
     *    jack LEDs light, and not one frame ever crosses. */
    if (result == ETH_OK)
    {
        result = Eth_Port_SetMiiMode(ETH_IF_MII_MODE);
    }

    /* 4. PHY reset pulse, both delays taken from the datasheet. */
    if (result == ETH_OK)
    {
        result = Eth_If_ResetPhy();
    }

    /* 5. MAC. This programs the MDIO clock divider from the CSR clock, which
     *    is why the PHY cannot be spoken to before it - and why the MAC is
     *    initialised before the PHY even though the PHY is further from the
     *    CPU. Reception stays disabled until Eth_Start. */
    if (result == ETH_OK)
    {
        result = Eth_Mac_Init();
    }

    if (result == ETH_OK)
    {
        result = Eth_Mac_SetMacAddress(&Eth_If_StationAddr);
    }

    /* 6a. Probe before init. Confirming the identity registers separates
     *     "the PHY is not answering at all" from "something answered but it
     *     is not the part this driver knows", and those have entirely
     *     different causes - reset line and pad mux for the first, a
     *     populated-wrong board or a floating bus for the second. */
    if (result == ETH_OK)
    {
        result = Eth_If_Phy->probe(&Eth_Mac_MdioOps, ETH_IF_PHY_ADDR);
    }

    /* 6b. Now configure it and start auto-negotiation. */
    if (result == ETH_OK)
    {
        result = Eth_If_Phy->init(&Eth_Mac_MdioOps, ETH_IF_PHY_ADDR);
    }

    /* Take a first link reading so that Eth_GetLinkState is meaningful
     * before the main loop has ever run. Auto-negotiation will still be in
     * progress, so a "down" here is expected and is not a failure. */
    if (result == ETH_OK)
    {
        (void)Eth_If_RefreshLink(&changed);
    }

    /* 7. Protocol layer last: it is the only step that cannot fail for a
     *    hardware reason, so putting it last keeps every hardware failure
     *    ahead of it in the sequence and easier to localise. */
    /* Static analysis reports this test as a duplicate of the one above,
     * which it is: the link reading deliberately discards its result, so
     * nothing between the two can change "result". Keeping the guard anyway
     * means step 7 cannot be reached by accident if a later edit gives the
     * link reading a failure path, and every step in this sequence then
     * reads the same. Not a defect - reviewed and kept on purpose. */
    /* cppcheck-suppress duplicateCondition */
    if (result == ETH_OK)
    {
        result = ETH_IF_NET_INIT();
    }

    if (result == ETH_OK)
    {
        Eth_If_State = ETH_IF_STATE_INIT;
    }

    return result;
}

Eth_ReturnType Eth_Start(void)
{
    Eth_ReturnType result;

    if (Eth_If_State != ETH_IF_STATE_INIT)
    {
        result = ETH_E_STATE;
    }
    else
    {
        /* Apply speed and duplex before enabling the datapath, so the very
         * first frame out is clocked correctly. With no link yet this
         * installs the 100 Mbit/s full duplex default, which is also what
         * MAC loopback needs - that is what lets the self test run on a
         * board with nothing plugged in. */
        result = Eth_If_ApplyLinkParams();

        if (result == ETH_OK)
        {
            result = Eth_Mac_Start();
        }

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
        if (result == ETH_OK)
        {
            /* Last, and only on the success path. Eth_Mac_Start() has armed
             * the descriptors and set RIE inside the MAC; until both that and
             * this have happened no frame can raise the vector, and after
             * both, one can - so this single line is the moment the interface
             * becomes live. Unmasking any earlier would expose the handler to
             * a ring it could not safely touch. */
            Eth_Port_EnableRxInterrupt();
            Eth_If_LastLinkPollMs = Eth_Port_GetTimeMs();
        }
#endif

        /* Static analysis reports this condition as a duplicate of the one
         * above, which it is - Eth_Port_EnableRxInterrupt() cannot fail, so
         * nothing between the two can change "result". Kept separate for the
         * same reason as the equivalent guard in Eth_Init(): every step in
         * the sequence then reads alike, and a later edit that gives the
         * enable a failure path is already handled. It also keeps the state
         * transition outside the conditional block, so the polled build -
         * where everything above vanishes with the #if - has an identical
         * shape. Reviewed and kept on purpose. */
        /* cppcheck-suppress duplicateCondition */
        if (result == ETH_OK)
        {
            Eth_If_State = ETH_IF_STATE_RUNNING;
        }
    }

    return result;
}

Eth_ReturnType Eth_MainFunction(void)
{
    Eth_ReturnType result = ETH_OK;
    bool           changed;

    if (Eth_If_State != ETH_IF_STATE_RUNNING)
    {
        result = ETH_E_STATE;
    }
    else
    {
#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
        uint32_t now;

        /* The ring is drained if, and ONLY IF, the handler said a frame
         * arrived. That restraint is the whole design, and it is not an
         * optimisation.
         *
         * Draining unconditionally as well would be harmless in operation
         * and fatal to the evidence: the interface would go on working with
         * the vector unrouted, the controller masked, or RIE never set, and
         * every test meant to prove interrupt mode would pass without one
         * interrupt having been taken. Because the drain is conditional,
         * a working ping is by itself proof that the vector fired - there is
         * no other path by which a frame can leave the ring.
         *
         * Consume BEFORE draining, never after. An interrupt landing during
         * the drain then re-arms the flag and the next pass drains again.
         * The other order would clear a flag raised for a frame that arrived
         * after the scan, and lose it until the following packet. */
        if (Eth_Mac_ConsumeRxEvent())
        {
            Eth_If_DrainRx((uint32_t)ETH_IF_RX_BUDGET, true);
        }

        /* Timed, not counted - see Eth_If_LastLinkPollMs. */
        now = Eth_Port_GetTimeMs();
        if ((now - Eth_If_LastLinkPollMs) >= (uint32_t)ETH_CFG_LINK_POLL_MS)
        {
            Eth_If_LastLinkPollMs = now;
            Eth_If_PollCount++;

            result = Eth_If_RefreshLink(&changed);

            if (changed)
            {
                /* A link partner can renegotiate at any moment, so this is
                 * not only a link-up event: a switch renegotiating from 100
                 * full to 10 half has to reach MAC_CONFIGURATION or the
                 * transmit path starts producing nothing but errors. */
                (void)Eth_If_ApplyLinkParams();
            }

            /* After the link refresh, so the protocol layer sees the state
             * this pass established, not the previous one. */
            ETH_IF_NET_PERIODIC(Eth_If_Link.up);
        }
#else
        /* Receive first. It is the only work with a deadline: the ring is
         * finite and the wire does not wait. */
        Eth_If_DrainRx((uint32_t)ETH_IF_RX_BUDGET, true);

        /* MISRA deviation: Rule 10.1 would object to using the counter in a
         * bitwise expression; a mask is used rather than a modulo because
         * the divisor is a power of two and this runs on every pass. */
        Eth_If_PollCount++;
        if ((Eth_If_PollCount & (ETH_IF_LINK_POLL_DIVISOR - 1UL)) == 0UL)
        {
            result = Eth_If_RefreshLink(&changed);

            if (changed)
            {
                /* A link partner can renegotiate at any moment, so this is
                 * not only a link-up event: a switch renegotiating from 100
                 * full to 10 half has to reach MAC_CONFIGURATION or the
                 * transmit path starts producing nothing but errors. */
                (void)Eth_If_ApplyLinkParams();
            }

            /* After the link refresh, so the protocol layer sees the state
             * this pass established, not the previous one. */
            ETH_IF_NET_PERIODIC(Eth_If_Link.up);
        }
#endif
    }

    return result;
}

Eth_ReturnType Eth_GetLinkState(Eth_LinkStateType *state)
{
    Eth_ReturnType result;

    if (state == NULL)
    {
        result = ETH_E_PARAM;
    }
    else if (Eth_If_State == ETH_IF_STATE_UNINIT)
    {
        result = ETH_E_STATE;
    }
    else
    {
        *state = Eth_If_Link;
        result = ETH_OK;
    }

    return result;
}

Eth_ReturnType Eth_SelfTestLoopback(void)
{
    Eth_ReturnType result;
    Eth_ReturnType restore;

    if (Eth_If_State != ETH_IF_STATE_RUNNING)
    {
        result = ETH_E_STATE;
    }
    else
    {
        result = Eth_Mac_SetLoopback(ETH_LOOPBACK_MAC);

        if (result == ETH_OK)
        {
            result = Eth_If_LoopbackExchange();

            /* Restore unconditionally. Leaving the MAC looped back would
             * make every later test pass for the wrong reason - frames would
             * appear to be received while nothing ever reached the wire. */
            restore = Eth_Mac_SetLoopback(ETH_LOOPBACK_NONE);
            if (result == ETH_OK)
            {
                result = restore;
            }

            /* Enabling loopback forces full duplex in MAC_CONFIGURATION, so
             * the real link parameters have to be written back afterwards or
             * a half-duplex link silently keeps the forced setting. */
            (void)Eth_If_ApplyLinkParams();
        }
    }

    return result;
}

/**
 * \brief Run the loopback exchange with the PHY looped instead of the MAC.
 *
 * \details
 * The MAC is explicitly taken OUT of loopback first. Leaving it looped would
 * short-circuit the very path this test exists to exercise, and the test
 * would pass whether or not a single pin was configured correctly.
 *
 * Speed and duplex are pushed to the MAC to match what the PHY has been
 * forced to. The PHY driver forces 100 Mbit/s full duplex while looped, and
 * a MAC still configured for the previously negotiated rate frames
 * incorrectly.
 *
 * Everything is restored on every path, including failures.
 */
Eth_ReturnType Eth_SelfTestPhyLoopback(void)
{
    Eth_ReturnType result;
    Eth_ReturnType restore;

    if (Eth_If_State != ETH_IF_STATE_RUNNING)
    {
        result = ETH_E_STATE;
    }
    else if (Eth_If_Phy->setLoopback == NULL)
    {
        /* A PHY driver is not obliged to support loopback. Saying so plainly
         * is better than reporting a datapath failure that never happened. */
        result = ETH_E_STATE;
    }
    else
    {
        result = Eth_Mac_SetLoopback(ETH_LOOPBACK_NONE);

        if (result == ETH_OK)
        {
            result = Eth_If_Phy->setLoopback(&Eth_Mac_MdioOps,
                                             ETH_IF_PHY_ADDR, true);
        }

        if (result == ETH_OK)
        {
            result = Eth_Mac_SetLinkParams(ETH_SPEED_100_MBPS,
                                           ETH_DUPLEX_FULL);
        }

        if (result == ETH_OK)
        {
            result = Eth_If_LoopbackExchange();
        }

        /* Release the loop unconditionally: a PHY left looped reports link up
         * and swallows every frame, which is a confusing state to leave
         * behind after a failed test. */
        restore = Eth_If_Phy->setLoopback(&Eth_Mac_MdioOps,
                                          ETH_IF_PHY_ADDR, false);
        if (result == ETH_OK)
        {
            result = restore;
        }

        (void)Eth_If_ApplyLinkParams();
    }

    return result;
}

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)

void Eth_WaitForEvent(void)
{
    /* The whole point of the critical region is the gap between the test and
     * the sleep. Without it: the test finds no event, and before the sleep
     * begins a frame arrives, the handler runs, sets the flag and returns -
     * and the core then sleeps on a flag that is already set, with nothing
     * left to wake it. The interface goes deaf until the NEXT frame, which
     * on a request/response protocol like ping is for ever, because the next
     * frame is the one waiting for our reply.
     *
     * Masking makes the two steps one. An interrupt arriving inside the
     * region cannot run, so it cannot be missed; and WFI still wakes on it
     * (pending and enabled at the controller is enough - PRIMASK only stops
     * it being taken), so the handler runs a moment later in ExitCritical
     * and the loop comes straight back round. */
    Eth_Port_EnterCritical();

    if (!Eth_Mac_RxEventPending())
    {
        Eth_Port_Sleep();
    }

    Eth_Port_ExitCritical();
}

/**
 * \brief Wait for the receive interrupt to announce the self-test frame.
 *
 * \details
 * Deliberately NOT Eth_If_LoopbackExchange(). That routine polls
 * Eth_Mac_Receive() until the descriptor comes back, which proves the
 * datapath and says nothing whatever about interrupts - it would pass with
 * the vector unrouted and the controller masked. What is wanted here is the
 * opposite: wait on the flag that ONLY the handler can set, and let the
 * frame be found afterwards.
 *
 * \return ETH_OK when the handler ran; ETH_E_TIMEOUT when nothing set the
 *         flag within the poll limit.
 */
static Eth_ReturnType Eth_If_AwaitRxInterrupt(void)
{
    Eth_ReturnType result = ETH_E_TIMEOUT;
    uint32_t       poll;

    for (poll = 0UL; poll < ETH_IF_LOOPBACK_POLL_LIMIT; poll++)
    {
        if (Eth_Mac_RxEventPending())
        {
            result = ETH_OK;
            break;
        }

        Eth_Port_DelayUs((uint32_t)ETH_IF_LOOPBACK_POLL_US);
    }

    return result;
}

Eth_ReturnType Eth_SelfTestRxInterrupt(void)
{
    Eth_ReturnType result;
    Eth_ReturnType restore;
    Eth_BufferType tx;
    Eth_BufferType rx;

    if (Eth_If_State != ETH_IF_STATE_RUNNING)
    {
        result = ETH_E_STATE;
    }
    else
    {
        /* MAC-internal loopback, so this needs no cable, no link partner and
         * no PHY. The frame is turned round inside the MAC and lands in the
         * receive ring exactly as a frame off the wire would, raising RI in
         * the same way - which is the only part being measured. */
        result = Eth_Mac_SetLoopback(ETH_LOOPBACK_MAC);

        if (result == ETH_OK)
        {
            /* Start from a ring with nothing in it AND from a cleared flag.
             * A flag left set by earlier traffic would let this pass without
             * an interrupt having been taken at all - precisely the failure
             * this test exists to rule out. */
            Eth_If_DrainRx((uint32_t)ETH_IF_PURGE_LIMIT, false);
            (void)Eth_Mac_ConsumeRxEvent();

            result = Eth_Mac_ProvideTxBuffer(&tx);

            if (result == ETH_OK)
            {
                Eth_If_BuildTestFrame(tx.data);
                result = Eth_Mac_Transmit(&tx, ETH_IF_TEST_FRAME_LEN);
            }

            if (result == ETH_OK)
            {
                /* The verdict. Nothing but Eth_Mac_RxIrqHandler() sets this
                 * flag, and nothing but the vector calls that handler, so
                 * ETH_OK here means the interrupt controller delivered
                 * interrupt 107 to ENET_2_Handler. A timeout means it did
                 * not, and says nothing about the frame - which is why the
                 * frame is checked separately below. */
                result = Eth_If_AwaitRxInterrupt();
            }

            if (result == ETH_OK)
            {
                /* Now that the interrupt is proven, confirm the ring really
                 * holds the frame the interrupt was announcing. Splitting
                 * the two makes a failure legible: a timeout above is an
                 * interrupt-delivery fault, a failure here is a datapath
                 * fault, and the two have nothing in common. */
                (void)Eth_Mac_ConsumeRxEvent();

                if (Eth_Mac_Receive(&rx) != ETH_OK)
                {
                    result = ETH_E_TIMEOUT;
                }
                else
                {
                    if (!Eth_If_CheckTestFrame(rx.data, rx.length))
                    {
                        result = ETH_E_HARDWARE;
                    }

                    (void)Eth_Mac_ReleaseRxBuffer(&rx);
                }
            }

            /* Restore unconditionally, on every path. A MAC left looped back
             * makes every later test pass for the wrong reason: frames appear
             * to be received while nothing reaches the wire. */
            restore = Eth_Mac_SetLoopback(ETH_LOOPBACK_NONE);
            if (result == ETH_OK)
            {
                result = restore;
            }

            /* Loopback forces full duplex in MAC_CONFIGURATION, so the real
             * link parameters must be written back or a half-duplex link
             * silently keeps the forced setting. */
            (void)Eth_If_ApplyLinkParams();
        }
    }

    return result;
}

#endif /* ETH_CFG_ENABLE_RX_INTERRUPT */

/** \} */ /* end of group eth_if */
