/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Mac_Eqos.h
 * \brief   Public interface of the Synopsys DesignWare DWC_EQOS MAC driver.
 *
 * \details
 * The DWC_EQOS is the Ethernet controller licensed by Synopsys and integrated,
 * essentially unchanged, into a large number of microcontrollers: the NXP
 * S32K3 EMAC, the i.MX RT ENET_QOS, the STMicroelectronics STM32MP1 and
 * STM32H5 ETH blocks and the Renesas RZ/N GETHER are all the same register
 * map with a different base address and different clock plumbing around it.
 *
 * This module therefore contains the register-level driver and nothing else.
 * It never names a device, a peripheral instance, a clock gate, a pin or a
 * cache controller. Every fact it needs about the surrounding SoC arrives
 * through \ref Eth_Port.h "Eth_Port.h": the register base address, the CSR
 * clock rate, a microsecond delay and two cache maintenance operations.
 * Retargeting the stack to another DWC_EQOS device means writing a new port
 * and recompiling this file unchanged - which is the entire reason the split
 * exists.
 *
 * \par Layering
 * \verbatim
 *   application / IP / ARP
 *        |
 *   Eth_Mac_Eqos   <-- this module: descriptors, MTL/DMA setup, MDIO
 *        |
 *   Eth_Port       <-- SoC glue: clocks, pins, MII mode, cache, delay
 *        |
 *   silicon
 * \endverbatim
 *
 * \par Threading and interrupts
 * The data path is polled and single-context. The driver takes no lock and
 * its ring bookkeeping is not re-entrant, so every function documented below
 * must be called from one context only - typically the main loop. If the
 * application needs to call them from more than one, the application owns the
 * mutual exclusion.
 *
 * With ETH_CFG_ENABLE_RX_INTERRUPT set to 1 that rule does not relax: it
 * gains exactly one exception, Eth_Mac_RxIrqHandler(), which is the only
 * function here that may be called from interrupt context - and the only one
 * that must not be called from anywhere else. The contract is set out under
 * "Receive interrupt" below. With the option at its default of 0 the driver
 * enables no interrupt source at all and none of that applies.
 *
 * \par Receive interrupt
 * This section describes the build in which ETH_CFG_ENABLE_RX_INTERRUPT is 1.
 * The functions it names are declared only in that build, so a polled build
 * rejects a call to one of them at compile time rather than at link time.
 *
 * What the driver does: it sets DMA_CH0_INTERRUPT_ENABLE.RIE and .NIE, and
 * nothing else. Transmit, abnormal-summary and buffer-unavailable causes stay
 * disabled, so the only condition that can raise the EMAC line is a receive
 * completion on DMA channel 0. It does not touch the NVIC, does not set a
 * priority and does not install a vector: on a bare-metal image the vector
 * table is a link-time artefact, and only the application knows where its own
 * table lives and what priority the Ethernet line deserves.
 *
 * What the application does:
 *   -# put Eth_Mac_RxIrqHandler() in the vector the integration routes DMA
 *      channel 0 receive completion to - on the S32K344 that is EMAC_2,
 *      interrupt number 107, the entry the reference manual labels
 *      "Rx interrupt 0". An integration that combines the channel causes onto
 *      one common line instead uses that vector; the handler may be hooked to
 *      more than one of them, since it acknowledges only the status bits it
 *      finds set and an entry that finds none costs a flag write;
 *   -# enable that line in the NVIC only after Eth_Mac_Init() has returned
 *      ETH_OK, never before, because until then the driver has not latched
 *      the register base the handler needs;
 *   -# call Eth_Mac_ConsumeRxEvent() from the main loop, and drain the ring
 *      with Eth_Mac_Receive() - directly or through Eth_MainFunction() - when
 *      it returns true.
 *
 * Which functions may be called from the ISR: Eth_Mac_RxIrqHandler(), and no
 * other. Not Eth_Mac_Receive(), not Eth_Mac_ReleaseRxBuffer(), not
 * Eth_Mac_Transmit(), not Eth_Mac_ProvideTxBuffer(), not the MDIO accessors,
 * not Eth_Mac_Init(), Eth_Mac_Start() or Eth_Mac_Stop(). Those walk the
 * descriptor rings and the ring bookkeeping, which stays the private property
 * of the single main-loop context; calling one of them from an interrupt
 * corrupts a ring index at the moment the main loop is halfway through
 * updating it, and the failure surfaces much later as a frame delivered
 * twice or a descriptor never returned to the DMA.
 *
 * Which may be called from either context: Eth_Mac_ConsumeRxEvent(), because
 * it only reads and clears one flag. Eth_Mac_SetRxNotification() is
 * task-context only.
 *
 * Why no critical section is needed anywhere in the main-loop path: the
 * handler touches exactly two things. It writes DMA_CH0_STATUS, which is
 * write-one-to-clear, so it can be written from two contexts without a
 * read-modify-write and without either losing a bit the other set - the
 * handler writes back only the bits it read as set, and a bit the DMA raises
 * in between is left standing rather than being silently dropped. And it sets
 * one volatile bool. It reads no ring, holds no index and calls nothing else
 * in the driver, so there is no shared state for a lock to protect.
 *
 * What the application owns: the vector table entry, the NVIC enable and
 * priority, masking the line around anything of its own that must not be
 * interrupted, and the sleep decision. On the last of these, note that a
 * flag tested outside a critical section and a WFI is the classic lost-wakeup
 * shape - the frame that arrives between the test and the WFI leaves the core
 * asleep with work waiting. Test and sleep with interrupts masked, which
 * works because WFI wakes on a pending interrupt whether or not PRIMASK
 * allows it to be taken:
 * \verbatim
 *   for (;;)
 *   {
 *       __disable_irq();
 *       if (!Eth_Mac_ConsumeRxEvent())
 *       {
 *           __WFI();          // wakes on the EMAC interrupt, still masked
 *       }
 *       __enable_irq();       // the handler runs here and sets the flag
 *       (void)Eth_MainFunction();
 *   }
 * \endverbatim
 * Eth_MainFunction() is still called on every pass in that sketch, because
 * the receive interrupt says nothing about the PHY: the link poll inside it
 * has to keep running, and draining an empty ring costs nothing.
 *
 * \par Buffer ownership
 * Nothing in this stack allocates. Transmit and receive buffers are static
 * arrays owned by the driver and *lent* to the caller for the duration of one
 * exchange. Every lend has exactly one matching return:
 *   - \ref Eth_Mac_ProvideTxBuffer lends, \ref Eth_Mac_Transmit returns;
 *   - \ref Eth_Mac_Receive lends, \ref Eth_Mac_ReleaseRxBuffer returns.
 * Receive is therefore zero-copy: the caller parses the frame in the very
 * memory the DMA wrote it into.
 *
 * \note MISRA C:2012 - this header declares only fixed-width types (Dir 4.6)
 *       and no object with external linkage other than \ref Eth_Mac_MdioOps,
 *       which is defined in exactly one translation unit (Rule 8.6).
 */
#ifndef ETH_MAC_EQOS_H
#define ETH_MAC_EQOS_H

#include "Eth_Types.h"
#include "Eth_Phy.h"
/* Included for ETH_CFG_ENABLE_RX_INTERRUPT: the receive-interrupt entry
 * points exist only in that build, and a caller that reaches for one in a
 * polled build should be told so by the compiler rather than the linker. */
#include "Eth_Cfg.h"

/**
 * \defgroup eth_mac_eqos DWC_EQOS MAC driver
 * \brief Register-level driver for the Synopsys DesignWare DWC_EQOS Ethernet
 *        MAC, written to be portable across every SoC that integrates it.
 * \{
 */

/**
 * \brief Loopback selection for \ref Eth_Mac_SetLoopback.
 *
 * \details
 * MAC loopback is the single most valuable bring-up feature this driver has.
 * With it enabled the MAC connects its own transmit path back into its own
 * receive path *inside the controller*, so a frame handed to
 * \ref Eth_Mac_Transmit comes back out of \ref Eth_Mac_Receive without ever
 * reaching the PHY. That proves the descriptor rings, the OWN-bit handshake,
 * the DMA addresses, the cache maintenance and the MTL queue configuration
 * with no PHY programmed, no cable plugged in and no link partner present.
 * If loopback works and the wire does not, the fault is downstream of the
 * MAC; if loopback does not work, nothing downstream is worth debugging yet.
 */
typedef enum
{
    ETH_LOOPBACK_NONE = 0,  /**< Normal operation: transmit reaches the PHY. */
    ETH_LOOPBACK_MAC        /**< Transmit is looped into receive in the MAC. */
} Eth_MacLoopbackType;

/**
 * \brief Driver counters, maintained when ETH_CFG_ENABLE_STATS is non-zero.
 *
 * \details
 * These exist for bring-up, not for management. On a board that will not
 * pass traffic, the difference between "rxFrames stays at zero" (nothing is
 * arriving, so look at the PHY, the clock and the pins) and "rxErrors or
 * rxDropped is climbing" (frames are arriving and the MAC is rejecting them,
 * so look at filtering, buffer sizes and the ring) is most of the diagnosis.
 *
 * All counters are free-running and wrap at 2^32. They are never cleared
 * except by \ref Eth_Mac_Init.
 */
typedef struct
{
    /** Frames the DMA reported as transmitted without error. */
    uint32_t txFrames;
    /** Frames delivered to a caller by \ref Eth_Mac_Receive. */
    uint32_t rxFrames;
    /** Transmit descriptors completed with the error summary bit set. */
    uint32_t txErrors;
    /** Receive descriptors completed with the error summary bit set. */
    uint32_t rxErrors;
    /**
     * Times the receive ring ran dry, plus frames this driver could not use.
     *
     * Incremented when the DMA reports "receive buffer unavailable", which
     * means every descriptor was still owned by software - the caller is not
     * releasing receive buffers fast enough - and also when a frame spans
     * more than one buffer, which this single-buffer driver cannot deliver.
     *
     * A ring-dry event is not by itself a lost frame. The DMA suspends, the
     * MTL receive FIFO holds what arrives meanwhile, and the engine resumes
     * when the tail pointer is rewritten. Measured on the Raspberry Pi bench
     * on 2026-09-11: the peer put 1079 frames on the wire during the loss
     * tier, this counter rose by 8, and rxFrames rose by exactly 1079. A
     * frame is lost only when the FIFO itself overflows while the engine is
     * suspended; the MAC then sets the error summary on the next descriptor,
     * which lands in rxErrors, not here.
     */
    uint32_t rxDropped;
    /**
     * Bounded waits for the transmit engine that expired.
     *
     * Incremented by \ref Eth_Mac_Stop when descriptors handed to the DMA
     * were still owned by it after ETH_CFG_HW_SPIN_LIMIT polls. A non-zero
     * value means the transmit path stalled, which on RMII almost always
     * means the 50 MHz reference clock stopped.
     */
    uint32_t txTimeouts;
#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
    /**
     * Entries to 
ef Eth_Mac_RxIrqHandler that found RI actually set.
     *
     * The single most useful number in interrupt mode. Zero, on a board that
     * is nevertheless receiving frames, means the vector is not reaching the
     * handler and something else is draining the ring - the result is void
     * whatever else it shows.
     */
    uint32_t rxIrqCount;
    /**
     * Entries that found none of the acknowledged causes set.
     *
     * A handful is normal - the line can be shared, and an interrupt can be
     * taken just after the thread drained the cause. A count that tracks
     * rxIrqCount means the line is not being cleared and the part is
     * re-entering the vector, which shows up as a board that responds but
     * makes no forward progress.
     */
    uint32_t rxIrqSpurious;
    /**
     * Every DMA_CH0_STATUS bit that has EVER been seen set by the handler.
     *
     * Accumulated rather than sampled, because the interesting bits - RBU
     * when the ring overflowed, FBE for a bus error - are set for one
     * interrupt and cleared immediately, so a debugger looking at the live
     * register will essentially never catch them. Bit 7 is RBU; a set bit 7
     * after a flood is expected, and is the ring recovering, not a fault.
     */
    uint32_t rxIrqStatusSeen;
#endif
} Eth_MacStatsType;

/**
 * \brief Reset the controller and bring it to a configured, stopped state.
 *
 * \details
 * Performs the full DWC_EQOS initialisation sequence: DMA software reset,
 * system bus mode, MTL transmit and receive queue setup, receive queue to
 * DMA channel mapping, descriptor rings, buffer sizes, tail pointers and the
 * station address. Transmission and reception remain disabled until
 * \ref Eth_Mac_Start is called, so the caller can configure the PHY and the
 * link parameters first.
 *
 * The MDIO clock divider is derived here from Eth_Port_GetCsrClockHz(), so
 * MDIO becomes usable as soon as this function returns - before the link is
 * up and before \ref Eth_Mac_Start. That ordering matters: the PHY has to be
 * probed and auto-negotiated before the MAC can be told the line speed.
 *
 * May be called again at any time to force a clean restart; it re-runs the
 * software reset and clears all counters.
 *
 * \pre Eth_Port_EnableMacClock(), Eth_Port_SetMiiMode() and
 *      Eth_Port_ConfigurePins() have already succeeded. Reading a MAC
 *      register before the clock is running returns zero or hangs the bus.
 * \post The driver is stopped, the station address from Eth_Cfg.h is
 *       programmed, and MDIO is operational.
 *
 * \return Result of the initialisation.
 * \retval ETH_OK        Controller reset and configured.
 * \retval ETH_E_TIMEOUT The DMA software reset never self-cleared. On RMII
 *                       this is the classic symptom of a missing 50 MHz
 *                       reference clock: the reset cannot complete while any
 *                       of the controller's clocks are stopped.
 *
 * \warning Discards anything the DMA was doing, including a frame in flight.
 */
Eth_ReturnType Eth_Mac_Init(void);

/**
 * \brief Enable the transmitter, the receiver and both DMA engines.
 *
 * \details
 * The MAC is enabled before the DMA so that the transmit and receive paths
 * are ready to accept data the instant the engines start moving descriptors.
 *
 * \pre \ref Eth_Mac_Init has succeeded, and the link parameters have been set
 *      with \ref Eth_Mac_SetLinkParams if the link is not 100 Mbit/s full
 *      duplex.
 *
 * \return Result of the request.
 * \retval ETH_OK      Running.
 * \retval ETH_E_STATE The driver was not initialised, or is already running.
 */
Eth_ReturnType Eth_Mac_Start(void);

/**
 * \brief Stop both DMA engines and disable the MAC.
 *
 * \details
 * Waits, with a bound, for descriptors already handed to the transmit DMA to
 * complete, so a frame that was in flight is not truncated. If the wait
 * expires the driver stops anyway and counts a transmit timeout.
 *
 * \return Result of the request.
 * \retval ETH_OK      Stopped.
 * \retval ETH_E_STATE The driver was not running.
 */
Eth_ReturnType Eth_Mac_Stop(void);

/**
 * \brief Program the station MAC address into filter slot 0.
 *
 * \details
 * With the default packet filter the MAC accepts frames whose destination is
 * this address or the broadcast address, and discards everything else. ARP
 * therefore works, and unrelated traffic on the segment costs nothing.
 *
 * \param[in] addr Address to program. Copied; the caller may reuse or discard
 *                 the storage immediately.
 *
 * \return Result of the request.
 * \retval ETH_OK      Address programmed.
 * \retval ETH_E_PARAM \p addr was NULL.
 * \retval ETH_E_STATE The driver was not initialised.
 *
 * \note Safe to call while running; the filter takes effect on the next frame.
 */
Eth_ReturnType Eth_Mac_SetMacAddress(const Eth_MacAddrType *addr);

/**
 * \brief Tell the MAC what the PHY negotiated.
 *
 * \details
 * The DWC_EQOS has no way to observe the line rate for itself - in RMII the
 * reference clock is 50 MHz at both 10 and 100 Mbit/s, and the rate
 * difference is expressed as a 10-fold repetition of each di-bit. Software
 * must therefore copy the negotiated result into MAC_CONFIGURATION.FES
 * (speed) and MAC_CONFIGURATION.DM (duplex). Getting this wrong gives a link
 * that comes up and a transmit path that produces nothing but errors.
 *
 * \param[in] speed  ETH_SPEED_10_MBPS or ETH_SPEED_100_MBPS.
 * \param[in] duplex ETH_DUPLEX_HALF or ETH_DUPLEX_FULL.
 *
 * \return Result of the request.
 * \retval ETH_OK      Applied.
 * \retval ETH_E_PARAM Speed or duplex was ETH_*_UNKNOWN.
 * \retval ETH_E_STATE The driver was not initialised.
 *
 * \note Calling this while running is permitted, because a link partner can
 *       renegotiate at any time, but a frame in flight at that instant may be
 *       corrupted. Where it matters, stop, apply, and start again.
 */
Eth_ReturnType Eth_Mac_SetLinkParams(Eth_SpeedType speed,
                                     Eth_DuplexType duplex);

/**
 * \brief Enable or disable MAC-internal loopback.
 *
 * \details
 * Sets or clears MAC_CONFIGURATION.LM. See \ref Eth_MacLoopbackType for why
 * this is the first thing to run on a new board.
 *
 * Two things trip people up, and both are silent failures:
 *   -# Loopback happens *after* the transmit path and *before* the receive
 *      filter, so a looped frame is still filtered on its destination
 *      address. Send to the station address or to broadcast, or the frame is
 *      discarded and the test looks like a dead datapath.
 *   -# The MAC requires full duplex for loopback, so this function forces
 *      MAC_CONFIGURATION.DM while loopback is enabled. Re-apply the real link
 *      parameters with \ref Eth_Mac_SetLinkParams after turning it off.
 *
 * \param[in] mode ETH_LOOPBACK_MAC to loop, ETH_LOOPBACK_NONE for normal
 *                 operation.
 *
 * \return Result of the request.
 * \retval ETH_OK      Applied.
 * \retval ETH_E_PARAM \p mode was not a valid enumerator.
 * \retval ETH_E_STATE The driver was not initialised.
 */
Eth_ReturnType Eth_Mac_SetLoopback(Eth_MacLoopbackType mode);

/**
 * \brief Borrow a transmit buffer from the ring.
 *
 * \details
 * On success \p buf describes driver-owned memory that the caller may fill
 * from offset zero - that is, starting at the destination MAC address of the
 * Ethernet header. The buffer stays lent until the matching
 * \ref Eth_Mac_Transmit; there is no way to hand it back unsent, so do not
 * ask for one until there is a frame to send.
 *
 * More than one buffer may be lent at a time. They are transmitted in the
 * order they were lent, because the DMA walks the ring in order: calling
 * \ref Eth_Mac_Transmit out of order is safe but simply leaves the engine
 * waiting at the gap until the missing buffer is sent.
 *
 * The ring deliberately keeps one descriptor permanently free. The DMA is
 * told where to stop by a tail pointer, and in a completely full ring that
 * pointer would coincide with the oldest descriptor still being processed,
 * which the hardware reads as "nothing to do". One spare slot removes the
 * ambiguity, at the cost of one buffer.
 *
 * \param[out] buf Receives the address, zero length and usable capacity of
 *                 the lent buffer. Capacity is ETH_FRAME_MAX, not the raw
 *                 buffer size, so a caller that fills to capacity cannot
 *                 build an over-long frame.
 *
 * \return Result of the request.
 * \retval ETH_OK          A buffer was lent.
 * \retval ETH_E_PARAM     \p buf was NULL.
 * \retval ETH_E_STATE     The driver was not initialised.
 * \retval ETH_E_NO_BUFFER Every transmit descriptor is either lent out or
 *                         still owned by the DMA. Retry after the hardware
 *                         has drained; this is back-pressure, not a fault.
 */
Eth_ReturnType Eth_Mac_ProvideTxBuffer(Eth_BufferType *buf);

/**
 * \brief Hand a filled transmit buffer to the DMA.
 *
 * \details
 * Flushes the buffer out of the data cache, writes the descriptor, transfers
 * ownership to the DMA and advances the transmit tail pointer. The call does
 * not wait for the frame to leave: completion is picked up later, inside
 * \ref Eth_Mac_ProvideTxBuffer or \ref Eth_Mac_Stop.
 *
 * Frames shorter than the 60-octet minimum are padded by the MAC, and the
 * FCS is appended by the MAC, so \p length is the true frame length with no
 * padding and no checksum.
 *
 * \param[in,out] buf    The buffer returned by \ref Eth_Mac_ProvideTxBuffer.
 *                       Cleared on success, so that reusing it is caught.
 * \param[in]     length Octets to transmit, from the destination MAC address
 *                       up to but excluding the FCS.
 *
 * \return Result of the request.
 * \retval ETH_OK         Queued for transmission.
 * \retval ETH_E_PARAM    \p buf was NULL, did not come from
 *                        \ref Eth_Mac_ProvideTxBuffer, or \p length was below
 *                        the 14-octet Ethernet header.
 * \retval ETH_E_TOO_LONG \p length exceeded ETH_FRAME_MAX.
 * \retval ETH_E_STATE    The driver was not running.
 */
Eth_ReturnType Eth_Mac_Transmit(Eth_BufferType *buf, uint16_t length);

/**
 * \brief Take delivery of one received frame, without copying it.
 *
 * \details
 * On success \p buf points into the DMA buffer the frame was written into and
 * \c length is the frame length with the 4-octet FCS already subtracted. The
 * buffer belongs to the caller until \ref Eth_Mac_ReleaseRxBuffer returns it.
 *
 * \warning Every lent receive buffer is one descriptor the DMA cannot use.
 *          Hold on to all of them and the ring starves: the controller
 *          reports "receive buffer unavailable", incoming frames pile up in
 *          the MTL FIFO and are lost once it overflows, and this function
 *          returns ETH_E_NO_DATA even though the wire is busy. Release each
 *          buffer as soon as the frame has been parsed or copied.
 *
 * Frames the hardware flagged as errored, and frames that spanned more than
 * one buffer, are recycled internally and counted; they are never handed up.
 *
 * \param[out] buf Receives the frame. Untouched unless ETH_OK is returned.
 *
 * \return Result of the request.
 * \retval ETH_OK        A frame was delivered.
 * \retval ETH_E_PARAM   \p buf was NULL.
 * \retval ETH_E_STATE   The driver was not running.
 * \retval ETH_E_NO_DATA No complete frame is waiting, or every descriptor is
 *                       lent out and the ring has starved.
 */
Eth_ReturnType Eth_Mac_Receive(Eth_BufferType *buf);

/**
 * \brief Return a receive buffer to the DMA.
 *
 * \details
 * Invalidates the buffer, re-arms its descriptor and pokes the receive tail
 * pointer, which also restarts the receive engine if it had suspended for
 * lack of descriptors.
 *
 * \param[in,out] buf A buffer previously obtained from \ref Eth_Mac_Receive.
 *                    Cleared on success, so that use after release is caught.
 *
 * \return Result of the request.
 * \retval ETH_OK      Returned to the ring.
 * \retval ETH_E_PARAM \p buf was NULL or does not identify a lent buffer.
 * \retval ETH_E_STATE The driver was not initialised.
 */
Eth_ReturnType Eth_Mac_ReleaseRxBuffer(Eth_BufferType *buf);

/**
 * \brief Read a clause-22 PHY register over MDIO.
 *
 * \details
 * Signature matches \ref Eth_PhyReadFn so it can be handed to a PHY driver
 * through \ref Eth_Mac_MdioOps.
 *
 * \param[in]  phyAddr MDIO address of the PHY, 0 to 31.
 * \param[in]  reg     Register number, 0 to 31.
 * \param[out] value   Register contents on success.
 *
 * \return Result of the transfer.
 * \retval ETH_OK        Register read.
 * \retval ETH_E_PARAM   \p value was NULL, or an address was out of range.
 * \retval ETH_E_STATE   The driver was not initialised.
 * \retval ETH_E_TIMEOUT The busy bit did not clear within
 *                       ETH_CFG_HW_SPIN_LIMIT polls.
 */
Eth_ReturnType Eth_Mac_MdioRead(uint8_t phyAddr, uint8_t reg, uint16_t *value);

/**
 * \brief Write a clause-22 PHY register over MDIO.
 *
 * \param[in] phyAddr MDIO address of the PHY, 0 to 31.
 * \param[in] reg     Register number, 0 to 31.
 * \param[in] value   Value to write.
 *
 * \return Result of the transfer.
 * \retval ETH_OK        Register written.
 * \retval ETH_E_PARAM   An address was out of range.
 * \retval ETH_E_STATE   The driver was not initialised.
 * \retval ETH_E_TIMEOUT The busy bit did not clear within
 *                       ETH_CFG_HW_SPIN_LIMIT polls.
 */
Eth_ReturnType Eth_Mac_MdioWrite(uint8_t phyAddr, uint8_t reg, uint16_t value);

/**
 * \brief Borrow the driver's counters.
 *
 * \return Pointer to the live counter block. Never NULL, and valid for the
 *         lifetime of the program; the values change under the caller's feet
 *         as traffic moves. When ETH_CFG_ENABLE_STATS is zero every field
 *         stays at zero.
 */
const Eth_MacStatsType *Eth_Mac_GetStats(void);

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)

/**
 * \brief Notification called from interrupt context when a frame arrives.
 *
 * \details
 * Optional, and NULL by default. It exists for the case the flag cannot
 * serve: waking a scheduler, where the main loop is blocked on an operating
 * system object rather than spinning on Eth_Mac_ConsumeRxEvent().
 *
 * It runs inside Eth_Mac_RxIrqHandler(), so everything that function may not
 * do, this may not do either: no driver call except Eth_Mac_ConsumeRxEvent(),
 * no ring access, and nothing long, because it delays every other interrupt
 * of lower or equal priority. Posting a semaphore or setting an event flag is
 * the intended body.
 *
 * It may be called without a frame being ready - see Eth_Mac_RxIrqHandler()
 * for why the handler is deliberately not choosy - so it must be idempotent.
 */
typedef void (*Eth_MacRxNotifyFn)(void);

/**
 * \brief Interrupt service entry point for DMA channel 0 receive completion.
 *
 * \details
 * The application hooks this to the EMAC receive vector; see "Receive
 * interrupt" in the file description for which vector that is and for the
 * full concurrency contract. It is the only function in this driver that may
 * be called from interrupt context, and it must not be called from any other.
 *
 * An ordinary void(void) function, with no compiler attribute: on Cortex-M
 * the hardware stacks the caller-saved registers and the exception return is
 * an ordinary function return, so the address of this function can be written
 * straight into the vector table. On an architecture whose vectors need a
 * calling-convention attribute, wrap it in a handler that does.
 *
 * What it does, and deliberately no more:
 *   -# reads DMA_CH0_STATUS;
 *   -# writes back the RI and NIS bits that were set, which is what drops the
 *      interrupt line. The register is write-one-to-clear, so writing back
 *      exactly what was read clears those causes and disturbs nothing else.
 *      Both bits matter: RI is the cause and NIS is the summary, and a
 *      summary bit left standing holds the line asserted for ever. That is
 *      the interrupt storm this function exists to prevent, and on a part
 *      whose main loop then never runs again it looks like a lockup rather
 *      than like an Ethernet fault;
 *   -# records the event for Eth_Mac_ConsumeRxEvent();
 *   -# calls the notification registered with Eth_Mac_SetRxNotification(),
 *      if there is one.
 *
 * It does not read a descriptor, does not deliver a frame and does not touch
 * the rings. Frames are still taken with Eth_Mac_Receive() from the main
 * loop; the interrupt only says when it is worth asking.
 *
 * The event is recorded on every entry, even when no status bit was set. A
 * spurious wake costs one scan of a ring that turns out to be empty, whereas
 * a missed wake leaves a frame sitting in a descriptor until something else
 * happens to call Eth_Mac_Receive() - and the main loop clearing RI itself,
 * inside Eth_Mac_Receive(), makes an empty-handed entry a normal event rather
 * than a fault.
 *
 * Safe to run at any point in the driver's life, including during
 * Eth_Mac_Init() and after Eth_Mac_Stop(), because none of the state it
 * touches belongs to the rings. Before the very first Eth_Mac_Init() it
 * returns without touching hardware, since the register base is not known
 * yet - and no interrupt can be pending then anyway, because the same
 * function is what enables the source.
 */
void Eth_Mac_RxIrqHandler(void);

/**
 * \brief Take the pending receive notification, if there is one.
 *
 * \details
 * Test-and-clear: returns whether a receive interrupt has been serviced since
 * the last call, and clears the record when it returns true. Callable from
 * either context.
 *
 * The clear is not atomic against the handler, and does not need to be. If
 * the handler sets the flag between the read and the clear, the event is
 * folded into the one being reported, and the caller drains the ring
 * immediately afterwards - by which time the descriptor for that frame is
 * already visible, because the DMA writes the descriptor back before it
 * raises RI. No frame can be stranded that way. What the caller must still
 * get right is the test-and-sleep sequence, which is a separate hazard; the
 * file description shows the shape.
 *
 * \return true if at least one receive interrupt was serviced since the
 *         previous call, false otherwise.
 *
 * \note Draining the ring without asking is always correct. This is an
 *       optimisation that lets the core sleep, not a precondition for
 *       Eth_Mac_Receive().
 */
bool Eth_Mac_ConsumeRxEvent(void);

/**
 * \brief Is a receive event outstanding, without consuming it?
 *
 * \details
 * Exists for one purpose: the test a caller makes immediately before going
 * to sleep. 
ef Eth_Mac_ConsumeRxEvent would be wrong there, because a
 * caller that tested and then slept would have thrown away the very event
 * that should have kept it awake.
 *
 * Must be called with interrupts masked if the answer is to be acted on -
 * see the sleep sequence in 
ef Eth_WaitForEvent. Called without masking
 * it is still safe, merely racy, and the race costs one extra pass around
 * the loop rather than a missed frame.
 *
 * 
eturn true when 
ef Eth_Mac_ConsumeRxEvent would return true.
 */
bool Eth_Mac_RxEventPending(void);

/**
 * \brief Register, or remove, the interrupt-context receive notification.
 *
 * \param[in] notify Function to call from Eth_Mac_RxIrqHandler(), or NULL to
 *                   remove the one registered. Not called before this
 *                   function has installed it, and not called after NULL has
 *                   removed it, except for an interrupt already in flight.
 *
 * \note Call from task context, not from the handler, and preferably while
 *       the EMAC interrupt line is masked or before it is enabled: a change
 *       made while an interrupt is in flight may take effect for that
 *       interrupt or not. The registration survives Eth_Mac_Init(), so a
 *       restart of the controller does not silently unhook the application.
 */
void Eth_Mac_SetRxNotification(Eth_MacRxNotifyFn notify);

#endif /* ETH_CFG_ENABLE_RX_INTERRUPT */

/**
 * \brief MDIO accessors for a PHY driver.
 *
 * \details
 * Passed to the \ref Eth_PhyDriverType entry points so that PHY code contains
 * no reference to the MAC and can be reused against any MDIO master.
 */
extern const Eth_PhyMdioType Eth_Mac_MdioOps;

/** \} */ /* end of group eth_mac_eqos */

#endif /* ETH_MAC_EQOS_H */
