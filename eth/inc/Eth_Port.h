/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * @file    Eth_Port.h
 * @brief   The contract an MCU port must satisfy.
 *
 * Everything the stack needs from a specific microcontroller is declared
 * here and nowhere else. Porting to a new device means providing one
 * translation unit that implements these functions; no file above this layer
 * changes.
 *
 * The split is deliberate: the MAC register driver (Eth_Mac_Eqos) targets
 * the Synopsys DWC_EQOS IP, which appears in many devices besides the
 * S32K344. Keeping clock gating, pin multiplexing and cache maintenance out
 * of that driver is what makes it reusable rather than device-locked.
 */
#ifndef ETH_PORT_H
#define ETH_PORT_H

#include "Eth_Types.h"
#include "Eth_Cfg.h"

/**
 * @brief Enable clocks and release the MAC from reset.
 *
 * Called once before any MAC register is touched. Until this returns ETH_OK,
 * reads of MAC registers may return zero or hang the bus.
 *
 * @return ETH_OK, or ETH_E_TIMEOUT if the clock did not come up.
 */
Eth_ReturnType Eth_Port_EnableMacClock(void);

/**
 * @brief Configure the pads carrying the MII/RMII and MDIO signals.
 *
 * Must leave receive pads as inputs. Some PHYs latch configuration straps
 * from their receive-side pins when reset is released, and a MAC driving
 * those lines at that moment corrupts the latched values.
 */
Eth_ReturnType Eth_Port_ConfigurePins(void);

/**
 * @brief Select MII or RMII at the SoC level.
 *
 * The DWC_EQOS itself has no interface-mode bit; the choice is made outside
 * the MAC in device-specific glue. Selecting the wrong one produces a link
 * that comes up while no data ever moves.
 */
Eth_ReturnType Eth_Port_SetMiiMode(Eth_MiiModeType mode);

/**
 * @brief Drive the PHY reset line.
 *
 * The port hides the electrical polarity and any glue logic in the path, so
 * the caller asks for the intent and never for a pin level.
 *
 * The parameter itself is documented at the definition in the port, which is
 * where every other function in this header describes its arguments too.
 * Describing it in both places makes Doxygen merge the two descriptions and
 * report the function as having twice the arguments it really has.
 */
void Eth_Port_SetPhyReset(bool asserted);

/**
 * @brief Base address of the MAC register block.
 */
uint32_t Eth_Port_GetMacBase(void);

/**
 * @brief Frequency in hertz of the clock feeding the MAC CSR interface.
 *
 * Used to derive the MDIO clock divider so that MDC stays within the 2.5 MHz
 * limit set by IEEE 802.3 clause 22.
 */
uint32_t Eth_Port_GetCsrClockHz(void);

/**
 * @brief Busy-wait for at least @p usec microseconds.
 */
void Eth_Port_DelayUs(uint32_t usec);

/**
 * @brief Make CPU writes in a buffer visible to the DMA.
 *
 * On a device with no data cache, or with the descriptor area mapped
 * non-cacheable, this may be empty - but it must still exist, because the
 * layers above are written as though caching is present.
 */
void Eth_Port_CacheFlush(const void *addr, uint32_t size);

/**
 * @brief Discard any cached copy so DMA writes become visible to the CPU.
 */
void Eth_Port_CacheInvalidate(const void *addr, uint32_t size);

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)

/* ---------------------------------------------------------------------- */
/* Interrupt-mode extensions                                               */
/*                                                                         */
/* Everything below is required ONLY when ETH_CFG_ENABLE_RX_INTERRUPT is    */
/* set. A port that runs the stack polled implements the eight functions    */
/* above and nothing else, which is why these are guarded rather than       */
/* simply added: bringing this stack up on a new device stays an            */
/* eight-function job, and the interrupt facilities are a second, optional  */
/* step taken once frames are known to move.                                */
/*                                                                         */
/* They are all here rather than in the MAC driver because not one of them  */
/* is a property of the DWC_EQOS. The interrupt number, the vector name,    */
/* the interrupt controller, the sleep instruction and the timer are all    */
/* facts about the microcontroller around the MAC.                          */
/* ---------------------------------------------------------------------- */

/**
 * @brief Start the millisecond time base and route the receive vector.
 *
 * Called once during Eth_Init(), before the MAC is started, and responsible
 * for two things a port alone can do: standing up whatever timer backs
 * Eth_Port_GetTimeMs(), and making the device's Ethernet receive interrupt
 * vector reach Eth_Mac_RxIrqHandler().
 *
 * The vector is wired here but left masked. Enabling it is a separate step -
 * see Eth_Port_EnableRxInterrupt() - so that the stack is never exposed to
 * an interrupt arriving before the descriptor rings it would touch exist.
 *
 * @return ETH_OK, or ETH_E_HARDWARE if the timer could not be configured.
 */
Eth_ReturnType Eth_Port_InitTimeBase(void);

/**
 * @brief Milliseconds since Eth_Port_InitTimeBase().
 *
 * Used only for coarse supervision - link polling and timeouts - so a tick
 * of one millisecond is ample and no better resolution is expected.
 *
 * The value wraps. Callers must compare elapsed intervals with unsigned
 * subtraction, never by comparing two absolute values, so that the wrap is
 * invisible to them.
 *
 * @return A free-running millisecond counter.
 */
uint32_t Eth_Port_GetTimeMs(void);

/**
 * @brief Unmask the MAC receive interrupt at the interrupt controller.
 *
 * Called by Eth_Start(), after the rings are armed. The MAC's own RIE bit is
 * set separately by the driver; both must be true before a frame can raise
 * an interrupt, and the split is what lets the stack be initialised safely
 * in any order.
 */
void Eth_Port_EnableRxInterrupt(void);

/**
 * @brief Mask the MAC receive interrupt at the interrupt controller.
 *
 * Must be idempotent, and safe to call from a state in which the interrupt
 * was never enabled.
 */
void Eth_Port_DisableRxInterrupt(void);

/**
 * @brief Begin a region during which the receive interrupt cannot be taken.
 *
 * Needed for exactly one thing: closing the window between testing whether
 * work is outstanding and going to sleep. Without it, an interrupt landing
 * inside that window sets its flag, finds the core still awake, and is
 * followed by a sleep that nothing will end - the lost-wakeup race.
 *
 * The region must be as short as a test and a branch. Nesting is not
 * required and is not used.
 *
 * @note Sleeping inside the region is not only allowed but is the entire
 *       purpose: Eth_Port_Sleep() must still wake, which on most
 *       architectures means masking at the core rather than at the
 *       controller.
 */
void Eth_Port_EnterCritical(void);

/**
 * @brief End the region opened by Eth_Port_EnterCritical().
 *
 * Any interrupt that became pending during the region is taken here.
 */
void Eth_Port_ExitCritical(void);

/**
 * @brief Sleep until an interrupt is pending.
 *
 * Called with the critical region held, having just established that there
 * is nothing to do. Must return when any interrupt becomes pending - and
 * crucially must still do so while interrupts are masked, since the masking
 * is what made the preceding test safe.
 *
 * A port with nothing better available may implement this as a no-op; the
 * loop above then spins instead of sleeping and remains correct, merely
 * awake. It must NOT wait for a condition of its own devising.
 */
void Eth_Port_Sleep(void);

#endif /* ETH_CFG_ENABLE_RX_INTERRUPT */

#endif /* ETH_PORT_H */
