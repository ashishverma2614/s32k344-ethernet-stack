/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_If.h
 * \brief   The single header an application includes to use this stack.
 *
 * \details
 * Everything below this header is layered: a portable DWC_EQOS register
 * driver (\ref Eth_Mac_Eqos.h), an MCU port (\ref Eth_Port.h), a PHY driver
 * behind a vtable (\ref Eth_Phy.h) and a small protocol layer. Each of those
 * has a reason to exist and a reason to be separate, and each has an
 * interface an application could in principle call directly.
 *
 * It should not have to. Bringing an Ethernet controller up is mostly a
 * question of doing a dozen things in exactly one order - clock, then pads,
 * then interface mode, then PHY reset, then MAC, then PHY, then protocols -
 * where every wrong order fails silently rather than loudly. Encoding that
 * order once, in one function, is worth more than the flexibility of letting
 * each application re-derive it. That function is \ref Eth_Init, and this
 * header exists so that an application needs nothing else.
 *
 * \par What the facade owns
 * - The initialisation order, and the documented reason for each step.
 * - Which PHY driver is linked in and at which MDIO address it answers.
 * - The cached link state, refreshed by polling and pushed into the MAC
 *   whenever it changes, because the DWC_EQOS cannot observe line rate for
 *   itself.
 * - Draining the receive ring and handing frames to the protocol layer,
 *   which is the one thing that must happen often enough or the ring starves.
 *
 * \par What it deliberately does not own
 * No interrupt handler, no timer, no task and no console. The stack is
 * polled: the application calls \ref Eth_MainFunction from its own loop and
 * decides how often. That keeps the stack usable from a bare `for(;;)`, from
 * an RTOS task, or from a timer callback without changing a line of it.
 *
 * \par Bring-up order
 * \ref Eth_SelfTestLoopback is the Tier 0 test from doc/TEST_PLAN.md: it
 * proves the descriptor rings, the DMA, the ownership handshake and the
 * cache maintenance with no PHY programmed, no magnetics and no cable. Run
 * it before anything is plugged in. If it fails, nothing that involves the
 * wire is worth debugging yet.
 *
 * \note MISRA C:2012 - this header declares fixed-width types only (Dir 4.6)
 *       and defines no object, so Rule 8.6 cannot be violated by including
 *       it from several translation units.
 */
#ifndef ETH_IF_H
#define ETH_IF_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"

/**
 * \defgroup eth_if Ethernet stack facade
 * \brief One-call initialisation, one-call polling, and the loopback self
 *        test - the whole application-visible surface of the stack.
 * \{
 */

/**
 * \brief Bring the whole stack from power-on to configured-but-stopped.
 *
 * \details
 * Runs the fixed initialisation order. The order is not arbitrary and every
 * step of it is a failure someone has already had:
 *
 * -# **MAC clock and reset release.** Until the clock runs, reads of MAC
 *    registers return zero or hang the bus, so nothing else can even be
 *    verified.
 * -# **Pad configuration, receive pads as inputs.** This happens *before*
 *    the PHY leaves reset. The KSZ8091 latches PHYAD and PME_EN off the pins
 *    it shares with CRS_DV and RXER at the instant reset is released; a MAC
 *    driving those lines then makes the PHY answer at an address nobody is
 *    looking at, which is indistinguishable from a dead MDIO bus.
 * -# **Interface mode.** The DWC_EQOS has no MII/RMII bit of its own; the
 *    choice is made in SoC glue. Wrong, and the link negotiates, comes up,
 *    lights the jack LEDs, and passes no data at all.
 * -# **PHY reset pulse.** Asserted, held for #ETH_CFG_PHY_RESET_HOLD_US,
 *    released, then #ETH_CFG_PHY_RESET_WAIT_US of settling before any MDIO
 *    access. Both are datasheet minima; undershooting either gives a part
 *    that works on some boards at some temperatures.
 * -# **MAC initialisation and station address.** The MDIO clock divider is
 *    programmed here, which is why the PHY cannot be probed before it.
 * -# **PHY probe, then PHY init.** Probe first: confirming the identity
 *    registers separates "the PHY is not answering" from "the PHY answered
 *    something unexpected", and those have completely different causes.
 * -# **Protocol layer.** Last, because it is the only step that cannot fail
 *    for a hardware reason.
 *
 * Transmission and reception stay disabled until \ref Eth_Start, so the
 * caller may inspect state, run diagnostics or change the station address in
 * between.
 *
 * \return Result of the sequence. The first step that fails aborts the rest
 *         and its own error code is returned unchanged, so the code names
 *         the layer that failed.
 * \retval ETH_OK         Stack initialised and stopped, ready for
 *                        \ref Eth_Start.
 * \retval ETH_E_TIMEOUT  A clock did not come up, the MAC software reset
 *                        never self-cleared, or MDIO never went idle. On
 *                        RMII all three have the same leading suspect: the
 *                        50 MHz reference clock is not reaching the MCU.
 * \retval ETH_E_HARDWARE The PHY answered but its identity registers do not
 *                        match the linked-in driver. A read of all-ones means
 *                        MDIO is floating; all-zeroes means the PHY is still
 *                        held in reset.
 * \retval ETH_E_PARAM    A lower layer rejected a configured constant - a
 *                        misconfiguration in Eth_Cfg.h rather than a fault.
 *
 * \post On success the driver is stopped, the station address from
 *       Eth_Cfg.h is programmed and MDIO is usable.
 * \note Safe to call again to force a clean restart. It re-runs the MAC
 *       software reset, which discards any frame in flight.
 */
Eth_ReturnType Eth_Init(void);

/**
 * \brief Enable the datapath.
 *
 * \details
 * Pushes the currently known link parameters into the MAC and then starts
 * the transmitter, the receiver and both DMA engines.
 *
 * Starting does not require the link to be up, and deliberately so. A board
 * whose cable is unplugged must still reach a state where the loopback self
 * test can run and where plugging the cable in later is enough; refusing to
 * start without a link would make the no-cable bring-up path impossible.
 * When the link is down the MAC is configured for 100 Mbit/s full duplex,
 * which is also what MAC-internal loopback requires, and the real parameters
 * are applied by \ref Eth_MainFunction as soon as the PHY reports them.
 *
 * \return Result of the request.
 * \retval ETH_OK      Running.
 * \retval ETH_E_STATE \ref Eth_Init has not succeeded, or the stack is
 *                     already running.
 */
Eth_ReturnType Eth_Start(void);

/**
 * \brief One pass of the polled main loop.
 *
 * \details
 * Does three things, in this order:
 * -# Drains the receive ring, handing each frame to the protocol layer and
 *    releasing the buffer immediately afterwards - even when the protocol
 *    layer rejects it. A frame that is not understood is not a reason to
 *    keep the buffer, and every buffer held is one descriptor the DMA cannot
 *    use.
 * -# Refreshes the cached link state from the PHY, but only every so many
 *    calls. An MDIO transaction is 32 bits at MDC, which is capped at
 *    2.5 MHz by clause 22, so a read costs on the order of 13 microseconds.
 *    Polling the PHY on every pass would spend most of the loop talking to
 *    the PHY instead of emptying the ring, which is exactly what makes rings
 *    starve.
 * -# Applies any change in speed or duplex to the MAC, because the DWC_EQOS
 *    cannot see the line rate: in RMII the reference clock is 50 MHz at both
 *    10 and 100 Mbit/s and the rate difference is carried by di-bit
 *    repetition. Software copying the negotiated result across is the only
 *    thing that makes 10 Mbit/s work.
 *
 * \par How often to call it
 * As often as the receive ring can fill. #ETH_CFG_RX_RING_LEN buffers hold
 * roughly 486 microseconds of back-to-back maximum-length frames at
 * 100 Mbit/s; a call period well inside that leaves margin, and a period
 * beyond it drops frames under sustained traffic while looking perfectly
 * healthy under a single ping.
 *
 * \return Result of the pass.
 * \retval ETH_OK        The pass completed. This is also the answer when no
 *                       frame arrived and the link is down - idleness is not
 *                       an error.
 * \retval ETH_E_STATE   The stack is not running.
 * \retval ETH_E_TIMEOUT The PHY could not be read over MDIO. This is a
 *                       genuine fault, not an idle condition: the link state
 *                       reported by \ref Eth_GetLinkState is now stale.
 */
Eth_ReturnType Eth_MainFunction(void);

/**
 * \brief Read the cached link state.
 *
 * \details
 * Returns the snapshot last taken by \ref Eth_MainFunction rather than
 * talking to the PHY, so it is cheap enough to call from anywhere - a status
 * LED update, a diagnostic dump - without slowing the receive path down. The
 * snapshot is at most one link-poll interval old.
 *
 * \param[out] state Receives the link state. Untouched on failure.
 *
 * \return Result of the request.
 * \retval ETH_OK      State copied.
 * \retval ETH_E_PARAM \p state was NULL.
 * \retval ETH_E_STATE \ref Eth_Init has not succeeded, so there is nothing
 *                     to report yet.
 */
Eth_ReturnType Eth_GetLinkState(Eth_LinkStateType *state);

/**
 * \brief Prove the datapath with MAC-internal loopback. No cable needed.
 *
 * \details
 * This is Tier 0.2 of doc/TEST_PLAN.md and the single most valuable test in
 * the stack. It puts the MAC in #ETH_LOOPBACK_MAC, where the transmit path
 * is wired back into the receive path *inside the controller*, sends one
 * known frame, waits for it to come back, and compares it octet for octet.
 *
 * What that exercises: the transmit descriptor ring, the OWN-bit handshake,
 * the DMA addresses, the cache maintenance, the receive ring, buffer
 * ownership, the MTL queue setup and the station address filter. What it
 * does not touch: the PHY, the RMII pins, the magnetics, the cable and any
 * link partner. So the verdict localises cleanly - if this passes and the
 * wire does not work, the fault is downstream of the MAC; if this fails,
 * nothing downstream is worth looking at yet.
 *
 * \par Details that make the test trustworthy
 * - The frame is addressed to the station's own MAC address. Loopback
 *   happens before the receive filter, so a frame sent to some arbitrary
 *   address would be discarded and the test would fail for a reason that
 *   looks like a dead datapath. Using the station address also means a
 *   byte-swapped \c Eth_Mac_SetMacAddress is caught here rather than on the
 *   wire a day later.
 * - The frame is exactly 60 octets, the Ethernet minimum. Anything shorter
 *   is padded by the MAC, so the received length would not equal the
 *   transmitted length and the comparison could not be exact.
 * - The payload is position-dependent, so a buffer that is duplicated,
 *   shifted or stale fails the comparison instead of passing it.
 * - The receive ring is drained first, so a frame that arrived from the wire
 *   before the test cannot be mistaken for the looped one.
 *
 * Loopback is switched off and the real link parameters re-applied before
 * returning, on every path including the failing ones.
 *
 * \return The verdict, chosen so that the code alone names the fault.
 * \retval ETH_OK          The frame came back identical. The driver is sound.
 * \retval ETH_E_STATE     The stack is not running; call \ref Eth_Start first.
 * \retval ETH_E_NO_BUFFER No transmit buffer was free. The ring is not
 *                         draining, which is itself a transmit-path fault.
 * \retval ETH_E_TIMEOUT   Nothing came back. The transmit descriptor was
 *                         accepted but no frame reached the receive ring:
 *                         suspect the OWN-bit handshake, the tail pointers,
 *                         or cache maintenance on the descriptor area.
 * \retval ETH_E_HARDWARE  A frame came back but did not match. Length or
 *                         content is wrong, which points at buffer
 *                         addressing or at a stale cache line rather than at
 *                         the ring mechanics.
 *
 * \pre \ref Eth_Start has succeeded.
 * \post Loopback is off and the MAC is back on the real link parameters.
 * \warning Traffic arriving from the wire during the test is discarded.
 */
Eth_ReturnType Eth_SelfTestLoopback(void);

/**
 * \brief Prove the datapath all the way to the transceiver pins.
 *
 * \retval ETH_OK         A frame crossed every RMII pin in both directions
 *                        and returned byte-identical.
 * \retval ETH_E_STATE    The stack is not running; call Eth_Start() first.
 * \retval ETH_E_TIMEOUT  Nothing came back. The transmit or receive pin
 *                        multiplexing is wrong, or the RMII reference clock
 *                        is missing or at the wrong frequency.
 * \retval ETH_E_HARDWARE Something came back but did not match, which points
 *                        at buffer addressing or cache maintenance.
 *
 * \details
 * This is the stronger of the two self tests and the one to reach for first.
 * Eth_SelfTestLoopback() turns the frame around inside the MAC, upstream of
 * the pads, so it validates the descriptor rings, the DMA and the buffers but
 * cannot see a pin or clock fault at all. This one loops inside the PHY, so
 * the frame must traverse TXD0, TXD1 and TX_EN outwards and RXD0, RXD1 and
 * RX_DV back, timed by the reference clock.
 *
 * Neither a cable nor a link partner is required.
 *
 * \note Running the two in order localises a fault immediately. MAC loopback
 *       passing while this one fails means the driver is sound and the
 *       problem is the pin mux or the clock. Both failing means the fault is
 *       in the driver, and the pins are not worth investigating yet.
 *
 * \warning Auto-negotiation is restarted when the loop is released, so the
 *          link takes a moment to come back afterwards.
 *
 * \pre Eth_Start() has completed successfully.
 */
Eth_ReturnType Eth_SelfTestPhyLoopback(void);

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)

/**
 * \brief Sleep until there is something for Eth_MainFunction() to do.
 *
 * \details
 * The idle half of the interrupt-mode main loop:
 *
 * \code
 *     for (;;)
 *     {
 *         (void)Eth_MainFunction();
 *         Eth_WaitForEvent();
 *     }
 * \endcode
 *
 * Returns when a receive interrupt has arrived, and also on any other
 * interrupt in the system - the millisecond tick among them, so it returns
 * at least once every millisecond whatever the traffic. That bound is what
 * lets the link poll stay timely on a segment with no traffic at all, and it
 * means a caller must never treat a return as proof that a frame arrived.
 * Eth_MainFunction() re-checks; this function only decides when to look.
 *
 * The test and the sleep are performed with interrupts masked, closing the
 * window in which a frame arriving between them would leave the core asleep
 * with its flag already set and nothing left to wake it.
 *
 * An application with its own work to do need not call this at all - a loop
 * that never sleeps is still correct, merely awake. What it must not do is
 * substitute a sleep of its own that waits on anything narrower than "any
 * interrupt".
 *
 * \pre Available only when ETH_CFG_ENABLE_RX_INTERRUPT is set.
 */
void Eth_WaitForEvent(void);

/**
 * \brief Prove that the receive interrupt is actually being delivered.
 *
 * \details
 * The third self test, and the only one that measures interrupt delivery
 * rather than the datapath. It puts the MAC into internal loopback, sends
 * the standard test frame, and waits on the event flag that ONLY
 * Eth_Mac_RxIrqHandler() sets. Nothing but the vector calls that handler, so
 * ETH_OK is direct evidence that interrupt 107 reached ENET_2_Handler.
 *
 * Neither a cable nor a link partner is required.
 *
 * \note Why this exists as a separate test. Eth_SelfTestLoopback() and
 *       Eth_SelfTestPhyLoopback() both poll Eth_Mac_Receive() until the
 *       descriptor comes back. That is right for what they measure, but it
 *       means BOTH of them pass perfectly well with the vector unrouted and
 *       the interrupt controller masked. Neither can tell you anything about
 *       interrupt mode, and reading them as though they could is exactly the
 *       sort of broken oracle this project has already lost a day to.
 *
 * \retval ETH_OK        The handler ran and the frame was correct.
 * \retval ETH_E_TIMEOUT No interrupt arrived. The datapath is not implicated
 *                       - look at the vector table entry, the controller
 *                       mask, and DMA_CH0_INTERRUPT_ENABLE.RIE.
 * \retval ETH_E_HARDWARE An interrupt arrived and the frame behind it was
 *                       wrong. That is a datapath fault, not an interrupt
 *                       fault; run Eth_SelfTestLoopback() next.
 *
 * \pre Eth_Start() has completed successfully.
 */
Eth_ReturnType Eth_SelfTestRxInterrupt(void);

#endif /* ETH_CFG_ENABLE_RX_INTERRUPT */

/** \} */ /* end of group eth_if */

#endif /* ETH_IF_H */
