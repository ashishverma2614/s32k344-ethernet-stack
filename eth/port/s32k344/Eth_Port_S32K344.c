/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Port_S32K344.c
 * \brief   NXP S32K344 implementation of the Eth_Port.h MCU contract.
 *
 * \details
 * This is the only translation unit in the stack that knows what device it is
 * running on. Everything above it - the DWC_EQOS MAC driver, the PHY driver,
 * the protocol layers - is written against Eth_Port.h and never names an
 * S32K3 register. Retargeting the stack to a different DWC_EQOS-bearing part
 * means replacing this one file.
 *
 * Five independent pieces of device glue live outside the MAC IP block on
 * this part, and every one of them fails silently when it is wrong. They are
 * collected here so that a bring-up has exactly one place to look:
 *
 *   1. MC_ME peripheral clock gating.  The EMAC sits in MC_ME partition 2,
 *      COFB set 1, bit 0. Without that clock the MAC register block reads
 *      back as zeros and every MDIO transaction times out.
 *   2. SIUL2 pad multiplexing.  Outputs are selected by the pad's own
 *      MSCR.SSS; inputs are selected from the far end by an IMCR. Mixing the
 *      two up gives a link that comes up and never passes a frame.
 *   3. DCM_GPR.DCMRWF1[RMII_MII_SEL].  The MII/RMII choice is made outside
 *      the EQOS block entirely.
 *   4. Cortex-M7 L1 data cache maintenance around the descriptor rings.
 *   5. The MC_CGM MUX_0 clock tree.  Nothing in this project programs it, so
 *      every timing constant below is written for the FIRC reset default.
 *      That assumption is checked against the hardware at bring-up rather
 *      than trusted - see Eth_Port_CheckClockTree().
 *
 * \par Deliberate dependencies
 * This unit includes Eth_Board.h and Eth_Pinmux.h - the already-verified
 * board wiring and SIUL2 tables - rather than restating their constants. It
 * deliberately does NOT include Eth_Cfg.h: the port layer sits below stack
 * policy, and Eth_Cfg.h defines its own incompatible ETH_STATIC_ASSERT.
 *
 * \par MISRA C:2012
 *  - Dir 4.6  : only fixed-width types cross an interface boundary.
 *  - Rule 8.7 / 8.9 : every helper and every object here is file-scope static.
 *  - Rule 21.3: no dynamic memory; no allocation of any kind.
 *  - Rule 17.2: no recursion.
 *  Individual deviations are marked inline with "MISRA deviation:".
 */

#include <stddef.h>

#include "Eth_Port.h"
#include "S32K344_Regs.h"
#include "Eth_Board.h"
#include "Eth_Pinmux.h"
#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
/* The port owns the vector, because the vector's NAME is an S32K344 fact.
 * What it must call is Eth_Mac_RxIrqHandler(), which belongs to the EQOS
 * driver - so in interrupt mode, and only then, the port depends on the MAC
 * driver's header. That is one directed edge downward-to-upward, and it is
 * the alternative to making every application repeat the same four-line
 * shim; a port for another EQOS device is still one file.
 */
#include "Eth_Mac_Eqos.h"
#endif

/**
 * \defgroup EthPortS32K344 S32K344 MCU port
 * \brief    Device-specific half of the Ethernet stack.
 * \{
 */

/* ====================================================================== */
/* Tunables                                                               */
/* ====================================================================== */

/**
 * \defgroup EthPortS32K344_Cfg Port tunables
 * \brief Values that must be corrected if the clock tree is reconfigured.
 *
 * Both constants below may be overridden from the build system with -D. They
 * are not in Eth_Cfg.h because they are properties of the silicon setup, not
 * policy choices, and because a wrong value here has a different failure mode
 * from a wrong value there.
 * \{
 */

/**
 * \brief Frequency of the clock feeding the EMAC CSR (register) interface.
 *
 * On the S32K3 the EQOS CSR interface is clocked from AIPS_PLAT_CLK. This
 * project performs no clock-tree initialisation at all, so at the point the
 * Ethernet stack runs the device is still on its reset default: the FIRC at
 * 48 MHz, undivided. 48 MHz is therefore the honest value today.
 *
 * \note The only consumer is the MDIO clock-range divider (MAC_MDIO_Address.CR),
 *       which must keep MDC at or below the 2.5 MHz that IEEE 802.3 clause 22
 *       permits. The error is asymmetric and it matters which way you are
 *       wrong:
 *         - Declaring MORE than the truth picks a larger divider. MDC comes
 *           out slower than it needed to be. Harmless.
 *         - Declaring LESS than the truth picks a smaller divider and pushes
 *           MDC past 2.5 MHz. The PHY may answer intermittently, or answer
 *           with corrupted data, which reads exactly like a wiring fault.
 *       When in doubt, round UP.
 *
 * \warning If a clock-tree init is ever added (PLL up, MC_CGM MUX_0_DC_1
 *          reprogrammed), recompute AIPS_PLAT_CLK and set this to match, or
 *          pass -DETH_PORT_CSR_CLOCK_HZ=<value> from the build.
 *
 * \note This is not left to a reader noticing the warning above.
 *       Eth_Port_CheckClockTree() reads MC_CGM back at bring-up and
 *       Eth_Port_EnableMacClock() refuses to run if the silicon disagrees
 *       with the value declared here.
 */
#ifndef ETH_PORT_CSR_CLOCK_HZ
#define ETH_PORT_CSR_CLOCK_HZ       (48000000UL)
#endif

/**
 * \brief Core clock frequency, used only to turn microseconds into cycles.
 *
 * Same reasoning and same reset default as #ETH_PORT_CSR_CLOCK_HZ: FIRC at
 * 48 MHz with no divider.
 *
 * \note Here the safe direction is the opposite one. Under-declaring the core
 *       clock makes every delay SHORTER than asked for, and the PHY reset
 *       hold time is a hard datasheet minimum (500 us for the KSZ8091). Over-
 *       declaring only wastes time. When in doubt, round UP.
 *
 * \note Under-declaring is the failure this whole file most wants to avoid,
 *       because it is silent: the PHY reset pulse simply becomes too short
 *       and the board works or does not according to its temperature.
 *       Eth_Port_CheckClockTree() therefore proves the value against MC_CGM
 *       at bring-up instead of trusting it.
 */
#ifndef ETH_PORT_CORE_CLOCK_HZ
#define ETH_PORT_CORE_CLOCK_HZ      (48000000UL)
#endif

/** \} */ /* EthPortS32K344_Cfg */

/* ====================================================================== */
/* Local constants                                                        */
/* ====================================================================== */

/**
 * \defgroup EthPortS32K344_Priv Internal constants and helpers
 * \{
 */

/**
 * \brief Iterations to spin on a hardware handshake before giving up.
 *
 * Chosen so that a stuck bit costs a few tens of milliseconds rather than
 * wedging the CPU forever. Nothing here may block indefinitely: a port that
 * hangs on a missing clock is far harder to diagnose than one that returns
 * ETH_E_TIMEOUT.
 */
#define ETH_PORT_HW_SPIN_LIMIT      (1000000UL)

/* ---------------------------------------------------------------------- */
/* MC_ME                                                                  */
/* ---------------------------------------------------------------------- */

/**
 * \brief First half of the MC_ME control key.
 *
 * MC_ME will not act on a pending process update until this value and then
 * its complement are written back-to-back to CTL_KEY. The pair exists so that
 * a single stray store into MC_ME cannot re-gate a running peripheral.
 */
#define ETH_PORT_MCME_KEY_UNLOCK    (0x5AF0UL)

/** \brief Second half of the MC_ME control key; commits the pending update. */
#define ETH_PORT_MCME_KEY_COMMIT    (0xA50FUL)

/**
 * \brief EMAC bit within MC_ME PRTN2_COFB1_CLKEN / PRTN2_COFB1_STAT.
 *
 * The EMAC is peripheral request 32 of partition 2, which is bit 0 of the
 * COFB set 1 registers. Derivation, so that the next person does not have to
 * repeat it: partition 2's collection-of-functional-blocks numbering starts
 * at 0x4040_0000 and advances one request per 16 KB slot, so
 * (0x40480000 - 0x40400000) / 0x4000 = 32. Requests 0..31 are COFB set 0 and
 * 32..63 are COFB set 1, hence set 1 bit 0. The neighbours corroborate it:
 * request 29 lands on STM_1 at 0x40474000 and request 35 on LPUART_8 at
 * 0x4048C000, both of which match those peripherals' documented request
 * numbers.
 *
 * \note S32K344_Regs.h names MC_ME_PRTN2_COFB1_CLKEN_REQ32_MASK only. The
 *       status register mirrors the enable register bit for bit, so the same
 *       mask is used for both and is named here once rather than being
 *       written as a literal twice.
 */
#define ETH_PORT_MCME_EMAC_MASK     (MC_ME_PRTN2_COFB1_CLKEN_REQ32_MASK)

/* ---------------------------------------------------------------------- */
/* SIUL2 GPIO output data                                                 */
/* ---------------------------------------------------------------------- */

/** \brief Byte offset of the SIUL2 GPDO array from the SIUL2 base address. */
#define ETH_PORT_GPDO_BASE_OFFSET   (0x1300UL)

/** \brief Mask that rounds a pad number down to its containing 32-bit word. */
#define ETH_PORT_GPDO_WORD_MASK     (0xFFFFFFFCUL)

/** \brief Highest byte index inside one GPDO word. */
#define ETH_PORT_GPDO_BYTE_MAX      (3UL)

/**
 * \brief Byte offset of pad \p pad 's GPDO register from the SIUL2 base.
 *
 * SIUL2 presents GPDO as 8-bit registers, one per pad, but the bytes are
 * BYTE-SWAPPED inside each 32-bit word: within a word the pads appear in the
 * order n+3, n+2, n+1, n. Writing the naive offset 0x1300 + pad therefore
 * drives one of the three neighbouring pads instead - and on this board pad
 * 148 and pad 150 are other PTE lines, so the mistake shows up as "the PHY
 * never leaves reset" with no other symptom.
 *
 * \param[in] pad Pad (MSCR) index.
 * \return Byte offset from IP_SIUL2_BASE.
 */
#define ETH_PORT_GPDO_OFFSET(pad)                                          \
    (ETH_PORT_GPDO_BASE_OFFSET + ((uint32_t)(pad) & ETH_PORT_GPDO_WORD_MASK) \
     + (ETH_PORT_GPDO_BYTE_MAX - ((uint32_t)(pad) & ETH_PORT_GPDO_BYTE_MAX)))

/** \brief GPDO value that drives a pad high. */
#define ETH_PORT_GPDO_HIGH          ((uint8_t)1U)

/** \brief GPDO value that drives a pad low. */
#define ETH_PORT_GPDO_LOW           ((uint8_t)0U)

/*
 * Prove the swap formula against the register map instead of trusting a
 * comment. S32K344_Regs.h places GPDO149 at the offset the reference manual
 * gives it, 0x1396, so if the formula and the map ever disagree the build
 * fails, rather than a wrong pin being driven on the bench.
 */
ETH_STATIC_ASSERT(ETH_PORT_GPDO_OFFSET(ETH_PIN_PHY_RESET_MSCR) ==
                  (uint32_t)offsetof(SIUL2_Type, GPDO149),
                  gpdo_byte_swap);

/* Guard the pad table itself: an out-of-range MSCR index would scribble past
 * the array rather than fail. */
ETH_STATIC_ASSERT(ETH_PIN_PHY_RESET_MSCR < SIUL2_MSCR_COUNT, phy_reset_pad);
ETH_STATIC_ASSERT(ETH_PIN_MDIO_MSCR < SIUL2_MSCR_COUNT,      mdio_pad);

/* The MAC driver is handed this base address; catch a mistyped register
 * map at compile time rather than after an hour on a debugger. */
ETH_STATIC_ASSERT(IP_EMAC_BASE == 0x40480000UL, emac_base);

/* ---------------------------------------------------------------------- */
/* Cortex-M7 system control space                                         */
/* ---------------------------------------------------------------------- */

/*
 * This project uses no CMSIS core header, so the handful of core registers
 * needed
 * for cache maintenance and cycle counting are named here. The addresses are
 * architectural (ARMv7-M), not device-specific, and cannot move.
 */

/** \brief Configuration and Control Register; DC bit says if D-cache is on. */
#define ETH_PORT_SCB_CCR            (0xE000ED14UL)

/** \brief SCB_CCR.DC - data cache enable. */
#define ETH_PORT_SCB_CCR_DC         (0x00010000UL)

/** \brief Data Cache Invalidate by MVA to Point of Coherency. */
#define ETH_PORT_SCB_DCIMVAC        (0xE000EF5CUL)

/** \brief Data Cache Clean by MVA to Point of Coherency. */
#define ETH_PORT_SCB_DCCMVAC        (0xE000EF68UL)

/**
 * \brief Cortex-M7 L1 data cache line length in octets.
 *
 * Fixed by the implementation at 32; it is not configurable and not worth
 * reading back from CCSIDR. Every descriptor ring and DMA buffer the stack
 * hands to Eth_Port_CacheFlush() or Eth_Port_CacheInvalidate() must start on
 * a multiple of this and occupy a whole number of these - see the warning on
 * Eth_Port_CacheInvalidate().
 */
#define ETH_PORT_CACHE_LINE_SIZE    (32UL)

/**
 * \brief Mask that rounds an address down to a cache line boundary.
 *
 * Written out rather than derived with ~ so that its width cannot depend on
 * the width of unsigned long, which differs between the target toolchain and
 * any host compiler used for static analysis.
 */
#define ETH_PORT_CACHE_LINE_ALIGN   (0xFFFFFFE0UL)

/* Keep the two descriptions of a cache line from drifting apart. */
ETH_STATIC_ASSERT(ETH_PORT_CACHE_LINE_ALIGN ==
                  (0xFFFFFFFFUL - (ETH_PORT_CACHE_LINE_SIZE - 1UL)),
                  cache_line_align);

/** \brief Debug Exception and Monitor Control Register. */
#define ETH_PORT_SCB_DEMCR          (0xE000EDFCUL)

/** \brief DEMCR.TRCENA - master enable for DWT, ITM and the cycle counter. */
#define ETH_PORT_DEMCR_TRCENA       (0x01000000UL)

/** \brief DWT Lock Access Register; some M7 revisions gate DWT writes. */
#define ETH_PORT_DWT_LAR            (0xE0001FB0UL)

/** \brief Magic that unlocks #ETH_PORT_DWT_LAR. */
#define ETH_PORT_DWT_UNLOCK_KEY     (0xC5ACCE55UL)

/** \brief DWT Control Register. */
#define ETH_PORT_DWT_CTRL           (0xE0001000UL)

/** \brief DWT_CTRL.CYCCNTENA - run the cycle counter. */
#define ETH_PORT_DWT_CYCCNTENA      (0x00000001UL)

/** \brief DWT_CTRL.NOCYCCNT - reads 1 when no cycle counter is implemented. */
#define ETH_PORT_DWT_NOCYCCNT       (0x02000000UL)

/** \brief DWT Cycle Counter Register. */
#define ETH_PORT_DWT_CYCCNT         (0xE0001004UL)

/* ---------------------------------------------------------------------- */
/* Delay                                                                  */
/* ---------------------------------------------------------------------- */

/** \brief Microseconds per second, for the cycles-per-microsecond maths. */
#define ETH_PORT_US_PER_SECOND      (1000000UL)

/**
 * \brief Core cycles per microsecond, rounded up.
 *
 * Rounded up rather than truncated so that the computed delay is never short.
 */
#define ETH_PORT_CYCLES_PER_US                                             \
    ((ETH_PORT_CORE_CLOCK_HZ + (ETH_PORT_US_PER_SECOND - 1UL)) /           \
     ETH_PORT_US_PER_SECOND)

/**
 * \brief Largest slice of a delay handled in one go, in microseconds.
 *
 * Two reasons for chunking rather than one big multiply: usec *
 * cycles-per-microsecond must not overflow 32 bits, and the DWT cycle counter
 * wraps every 2^32 cycles (about 89 s at 48 MHz), so each measured interval
 * has to be comfortably shorter than that for the unsigned-difference trick
 * to remain valid.
 */
#define ETH_PORT_DELAY_CHUNK_US     (1000UL)

/**
 * \brief Assumed core cycles consumed by one iteration of the fallback loop.
 *
 * Deliberately pessimistic. The real loop - a volatile decrement - costs more
 * than this on every S32K3 memory it can execute from, so assuming 2 makes
 * the fallback delay LONGER than requested. Erring long is safe; erring short
 * violates the PHY's reset timing.
 */
#define ETH_PORT_FALLBACK_CYCLES    (2UL)

/** \} */ /* EthPortS32K344_Priv */

/* ====================================================================== */
/* File-scope state                                                       */
/* ====================================================================== */

/**
 * \brief Tri-state cache of whether the DWT cycle counter is usable.
 *
 * Probed once on the first delay. A plain bool would need a second flag to
 * distinguish "not probed" from "probed and unusable".
 */
typedef enum
{
    ETH_PORT_DWT_UNKNOWN = 0,   /**< Not probed yet.                        */
    ETH_PORT_DWT_USABLE,        /**< CYCCNT is running and counting.        */
    ETH_PORT_DWT_ABSENT         /**< No usable cycle counter; use the loop. */
} Eth_Port_DwtStateType;

/** \brief Result of the one-time DWT probe. */
static Eth_Port_DwtStateType Eth_Port_DwtState = ETH_PORT_DWT_UNKNOWN;

/* ====================================================================== */
/* Internal helpers                                                       */
/* ====================================================================== */

/**
 * \brief Data synchronisation barrier.
 *
 * Blocks until every outstanding explicit memory access has completed. Needed
 * after a register write whose effect a later access depends on, and around
 * cache maintenance, where the architecture makes it mandatory rather than
 * merely prudent.
 *
 * \note MISRA deviation: Rule 1.2 (language extensions). There is no ISO C
 *       construct that emits DSB, and omitting it is an architectural
 *       violation, not a style choice. Confined to this one function.
 */
static void Eth_Port_Dsb(void)
{
    __asm volatile ("dsb 0xF" ::: "memory");
}

/**
 * \brief Instruction synchronisation barrier.
 *
 * Flushes the pipeline so that instructions fetched after a cache or system
 * control change are fetched under the new state.
 *
 * \note MISRA deviation: Rule 1.2, as for Eth_Port_Dsb().
 */
static void Eth_Port_Isb(void)
{
    __asm volatile ("isb 0xF" ::: "memory");
}

/**
 * \brief Read a 32-bit memory-mapped register named by absolute address.
 *
 * \param[in] address Absolute register address.
 * \return Register contents.
 *
 * \note MISRA deviation: Rule 11.4 (conversion between an integer and a
 *       pointer). Registers outside S32K344_Regs.h - the ARMv7-M system
 *       control space - have no C object to name them, so the conversion is
 *       unavoidable. Every such conversion in this file goes through this
 *       function or Eth_Port_RegWrite(), so the deviation is auditable in one
 *       place instead of scattered.
 */
static uint32_t Eth_Port_RegRead(uint32_t address)
{
    return *(volatile uint32_t *)address;
}

/**
 * \brief Write a 32-bit memory-mapped register named by absolute address.
 *
 * \param[in] address Absolute register address.
 * \param[in] value   Value to store.
 *
 * \note MISRA deviation: Rule 11.4, as for Eth_Port_RegRead().
 */
static void Eth_Port_RegWrite(uint32_t address, uint32_t value)
{
    *(volatile uint32_t *)address = value;
}

/**
 * \brief Spin until every bit of \p mask reads as zero, or give up.
 *
 * \param[in] reg  Register to poll.
 * \param[in] mask Bits that must all clear.
 * \retval ETH_OK        The bits cleared.
 * \retval ETH_E_TIMEOUT #ETH_PORT_HW_SPIN_LIMIT iterations elapsed first.
 */
static Eth_ReturnType Eth_Port_WaitClear(volatile const uint32_t *reg,
                                         uint32_t mask)
{
    Eth_ReturnType result = ETH_E_TIMEOUT;
    uint32_t       spin;

    for (spin = 0UL; spin < ETH_PORT_HW_SPIN_LIMIT; spin++)
    {
        if ((*reg & mask) == 0UL)
        {
            result = ETH_OK;
            break;
        }
    }

    return result;
}

/**
 * \brief Spin until every bit of \p mask reads as one, or give up.
 *
 * \param[in] reg  Register to poll.
 * \param[in] mask Bits that must all set.
 * \retval ETH_OK        The bits set.
 * \retval ETH_E_TIMEOUT #ETH_PORT_HW_SPIN_LIMIT iterations elapsed first.
 */
static Eth_ReturnType Eth_Port_WaitSet(volatile const uint32_t *reg,
                                       uint32_t mask)
{
    Eth_ReturnType result = ETH_E_TIMEOUT;
    uint32_t       spin;

    for (spin = 0UL; spin < ETH_PORT_HW_SPIN_LIMIT; spin++)
    {
        if ((*reg & mask) == mask)
        {
            result = ETH_OK;
            break;
        }
    }

    return result;
}

/**
 * \brief Drive one SIUL2 pad's GPIO output data bit.
 *
 * \param[in] pad   Pad (MSCR) index.
 * \param[in] level #ETH_PORT_GPDO_HIGH or #ETH_PORT_GPDO_LOW.
 *
 * \pre The pad's MSCR must already have OBE set, otherwise the value is
 *      latched but never reaches the pin.
 *
 * \note MISRA deviation: Rule 11.4 (integer to pointer). GPDO is a byte-wide
 *       register selected arithmetically from a pad number, and a struct
 *       can only name it as one member per pad, which cannot be indexed.
 */
static void Eth_Port_GpdoWrite(uint32_t pad, uint8_t level)
{
    volatile uint8_t *const gpdo =
        (volatile uint8_t *)((uint32_t)IP_SIUL2_BASE +
                             ETH_PORT_GPDO_OFFSET(pad));

    *gpdo = level;
}

/**
 * \brief Burn approximately \p cycles core cycles without the DWT.
 *
 * \param[in] cycles Core cycles to consume.
 *
 * The counter is volatile so that the loop survives optimisation without
 * needing inline assembly; a volatile object must be loaded and stored on
 * every iteration, which the compiler is not permitted to elide.
 *
 * \note The real cost per iteration exceeds #ETH_PORT_FALLBACK_CYCLES, so
 *       this always overshoots. That is the intended direction of error.
 */
static void Eth_Port_SpinCycles(uint32_t cycles)
{
    volatile uint32_t counter = cycles / ETH_PORT_FALLBACK_CYCLES;

    while (counter > 0UL)
    {
        counter--;
    }
}

/**
 * \brief Probe and, if possible, start the DWT cycle counter.
 *
 * \return true when #ETH_PORT_DWT_CYCCNT can be trusted to advance.
 *
 * Runs its checks once and caches the answer. TRCENA must be set before the
 * DWT is writable at all, and some Cortex-M7 revisions additionally gate DWT
 * writes behind a lock register; both are handled. The final check is
 * empirical rather than architectural - the counter is read twice and must
 * have moved - because a counter that is present but frozen by an attached
 * debugger would otherwise turn every delay into a hang.
 */
static bool Eth_Port_DwtAvailable(void)
{
    uint32_t first;
    uint32_t second;

    if (Eth_Port_DwtState == ETH_PORT_DWT_UNKNOWN)
    {
        Eth_Port_RegWrite(ETH_PORT_SCB_DEMCR,
                          Eth_Port_RegRead(ETH_PORT_SCB_DEMCR) |
                          ETH_PORT_DEMCR_TRCENA);

        /* Harmless on parts that do not implement the lock. */
        Eth_Port_RegWrite(ETH_PORT_DWT_LAR, ETH_PORT_DWT_UNLOCK_KEY);

        if ((Eth_Port_RegRead(ETH_PORT_DWT_CTRL) &
             ETH_PORT_DWT_NOCYCCNT) != 0UL)
        {
            Eth_Port_DwtState = ETH_PORT_DWT_ABSENT;
        }
        else
        {
            Eth_Port_RegWrite(ETH_PORT_DWT_CTRL,
                              Eth_Port_RegRead(ETH_PORT_DWT_CTRL) |
                              ETH_PORT_DWT_CYCCNTENA);
            Eth_Port_Dsb();

            first  = Eth_Port_RegRead(ETH_PORT_DWT_CYCCNT);
            second = Eth_Port_RegRead(ETH_PORT_DWT_CYCCNT);

            if (second != first)
            {
                Eth_Port_DwtState = ETH_PORT_DWT_USABLE;
            }
            else
            {
                Eth_Port_DwtState = ETH_PORT_DWT_ABSENT;
            }
        }
    }

    return (Eth_Port_DwtState == ETH_PORT_DWT_USABLE);
}

/**
 * \brief Apply a range of cache maintenance operations, line by line.
 *
 * \param[in] opRegister Address of #ETH_PORT_SCB_DCCMVAC or
 *                       #ETH_PORT_SCB_DCIMVAC.
 * \param[in] addr       First octet of the region.
 * \param[in] size       Region length in octets.
 *
 * The start address is rounded DOWN to a line boundary and the loop runs
 * while the working address is below the unrounded end, so a region that
 * straddles a partial line at either end is still fully covered. Covering too
 * much is the only safe rounding: an uncovered partial line at the tail is
 * precisely the stale-descriptor bug this function exists to prevent.
 *
 * The whole operation is skipped when the data cache is disabled, which makes
 * a non-cached configuration genuinely free rather than merely correct.
 */
static void Eth_Port_CacheMaintain(uint32_t opRegister,
                                   const void *addr,
                                   uint32_t size)
{
    uint32_t line;
    uint32_t end;

    if ((addr != NULL) && (size > 0UL) &&
        ((Eth_Port_RegRead(ETH_PORT_SCB_CCR) & ETH_PORT_SCB_CCR_DC) != 0UL))
    {
        /* MISRA deviation: Rule 11.6 (pointer to integer). Cache maintenance
         * registers take a virtual address as data; there is no way to
         * express the operation without forming that integer. */
        end  = (uint32_t)addr + size;
        line = (uint32_t)addr & (uint32_t)ETH_PORT_CACHE_LINE_ALIGN;

        /* Order every prior explicit access ahead of the maintenance ops,
         * otherwise a buffered descriptor write can be cleaned before it has
         * reached the cache and be lost. */
        Eth_Port_Dsb();

        while (line < end)
        {
            Eth_Port_RegWrite(opRegister, line);
            line += ETH_PORT_CACHE_LINE_SIZE;
        }

        /* DSB completes the maintenance; ISB guarantees anything fetched
         * afterwards sees the new cache state. Both are architecturally
         * required, not defensive. */
        Eth_Port_Dsb();
        Eth_Port_Isb();
    }
}

/* ---------------------------------------------------------------------- */
/* EMAC functional clock selection (MC_CGM)                               */
/* ---------------------------------------------------------------------- */

/** \brief MC_CGM clock source encoding for EMAC_RMII_TX_CLK. */
#define ETH_PORT_CGM_SRC_EMAC_RMII_TX   (0x18UL)

/** \brief SELCTL field position in MC_CGM MUX_n_CSC. */
#define ETH_PORT_CGM_SELCTL_SHIFT       (24U)

/** \brief CLK_SW in MUX_n_CSC: request the switch to the new source. */
#define ETH_PORT_CGM_CLK_SW             (1UL << 2)

/** \brief SWIP in MUX_n_CSS: a switch is still in progress. */
#define ETH_PORT_CGM_SWIP               (1UL << 16)

/** \brief SELSTAT field position in MC_CGM MUX_n_CSS. */
#define ETH_PORT_CGM_SELSTAT_SHIFT      (24U)

/** \brief Five-bit mask for SELCTL / SELSTAT. */
#define ETH_PORT_CGM_SEL_MASK           (0x1FUL)

/** \brief DE in MUX_n_DC_0: divider enable. Without it the mux emits nothing. */
#define ETH_PORT_CGM_DE                 (1UL << 31)

/** brief DIV field position in MUX_n_DC_0. The field encodes (divider - 1). */
#define ETH_PORT_CGM_DIV_SHIFT          (16U)

/**
 * \brief Point the EMAC functional clock muxes at the RMII reference clock.
 *
 * \retval ETH_OK        All three muxes report the requested source.
 * \retval ETH_E_TIMEOUT A mux did not retire its switch.
 * \retval ETH_E_HARDWARE A mux retired but reports a different source.
 *
 * \details
 * MC_ME gates the EMAC's register interface; it does NOT provide the MAC's
 * functional transmit, receive and timestamp clocks. Those come from three
 * MC_CGM muxes, and out of reset all three have no source selected and their
 * dividers disabled.
 *
 * \note This is not a cosmetic omission. The DWC_EQOS software reset
 *       (DMA_MODE.SWR) is synchronised across the MAC's clock domains, so
 *       with no functional clock it never self-clears and MAC
 *       initialisation times out. The register interface still responds
 *       perfectly throughout - MAC_VERSION reads correctly - which makes the
 *       failure look like a broken reset rather than a missing clock.
 *
 * \note Both halves are required and were established on the board, not
 *       inferred. Selecting the source alone leaves SWR stuck: MUX_n_CSS
 *       reported SELSTAT = 0x18 with the switch complete, and SWR still did
 *       not clear. Only after setting DE in MUX_n_DC_0 did it clear. A
 *       divider that is selected but disabled passes no clock.
 *
 * \note In RMII both directions are timed by the single 50 MHz reference on
 *       the REF_CLK pad, which is why all three muxes take the same source
 *       rather than TX and RX taking different ones as they would in MII.
 *
 * The source encoding 0x18 is from the MUX_n_CSC.SELCTL enumeration in the
 * S32K344 SVD (the machine-readable register description), which names it
 * EMAC_RMII_TX_CLK.
 */
static Eth_ReturnType Eth_Port_SelectEmacClocks(void)
{
    /* MISRA deviation: Rule 11.4. Register pointers are formed from integer
     * addresses here as everywhere else in this file; the deviation is
     * funnelled through Eth_Port_RegRead/RegWrite so it stays auditable. */
    static const uint32_t muxCsc[3] = { 0x402D84C0UL, 0x402D8500UL, 0x402D8540UL };
    static const uint32_t muxCss[3] = { 0x402D84C4UL, 0x402D8504UL, 0x402D8544UL };
    static const uint32_t muxDc0[3] = { 0x402D84C8UL, 0x402D8508UL, 0x402D8548UL };

    const uint32_t select = (ETH_PORT_CGM_SRC_EMAC_RMII_TX <<
                             ETH_PORT_CGM_SELCTL_SHIFT);
    Eth_ReturnType result = ETH_OK;
    uint32_t       i;

    for (i = 0U; (i < 3U) && (result == ETH_OK); i++)
    {
        uint32_t spin = ETH_PORT_HW_SPIN_LIMIT;
        uint32_t css;

        /* Divider FIRST, then the source select. Programming the divider
         * before the switch means the mux never runs, even briefly, at a
         * rate the EMAC cannot accept.
         *
         * MUX_7 and MUX_8 carry the Tx and Rx clocks and must halve the
         * 50 MHz RMII reference to the 25 MHz the core expects. MUX_9 is the
         * timestamp clock and takes the reference undivided. Using the same
         * divider for all three - which is what this code did before - is
         * wrong for MUX_9. */
        Eth_Port_RegWrite(muxDc0[i],
                          ETH_PORT_CGM_DE |
                          (((i < 2U) ? 1UL : 0UL) << ETH_PORT_CGM_DIV_SHIFT));

        Eth_Port_RegWrite(muxCsc[i], select | ETH_PORT_CGM_CLK_SW);

        /* Wait for the switch to retire. Bounded: a mux with no viable
         * source would otherwise hang initialisation here forever. */
        do
        {
            css = Eth_Port_RegRead(muxCss[i]);
            spin--;
        } while (((css & ETH_PORT_CGM_SWIP) != 0UL) && (spin != 0UL));

        if (spin == 0UL)
        {
            result = ETH_E_TIMEOUT;
        }
        else if (((css >> ETH_PORT_CGM_SELSTAT_SHIFT) & ETH_PORT_CGM_SEL_MASK)
                 != ETH_PORT_CGM_SRC_EMAC_RMII_TX)
        {
            /* The switch completed but landed somewhere else, which means the
             * requested source is not available on this mux. */
            result = ETH_E_HARDWARE;
        }
        else
        {
            /* Configured. */
        }
    }

    if (result == ETH_OK)
    {
        Eth_Port_Dsb();
    }

    return result;
}

/* ---------------------------------------------------------------------- */
/* Clock tree verification (MC_CGM MUX_0)                                 */
/* ---------------------------------------------------------------------- */

/**
 * \defgroup EthPortS32K344_ClockCheck Clock tree verification
 * \brief Runtime proof that the timing constants still describe the silicon.
 *
 * #ETH_PORT_CORE_CLOCK_HZ and #ETH_PORT_CSR_CLOCK_HZ are asserted, not
 * measured. They are true only while nothing has programmed the clock tree,
 * and today nothing in this project does. The day something does, both become
 * wrong at once and nothing complains: every Eth_Port_DelayUs() shortens by
 * the same ratio the core clock rose by - including the KSZ8091's 500 us
 * minimum reset hold - and the result is a PHY that works on some boards at
 * some temperatures.
 *
 * The code below removes the need for anyone to notice. It reads the system
 * clock mux back and refuses to bring the MAC up when what it finds does not
 * match what the constants claim.
 * \{
 */

/**
 * \brief Set to 0 from the build to compile the clock-tree check out.
 *
 * The check can only validate a tree that is still rooted on the FIRC, which
 * is the only case it can derive a frequency for without inventing a number
 * (see Eth_Port_CheckClockTree()). An integrator who legitimately brings a
 * PLL up must therefore correct #ETH_PORT_CORE_CLOCK_HZ and
 * #ETH_PORT_CSR_CLOCK_HZ and build with -DETH_PORT_CLOCK_CHECK=0.
 *
 * That is not a loophole, it is the mechanism: switching it off is a
 * deliberate act that cannot be performed without reading the two constants
 * it disarms, and it makes the compiler say so on every build.
 */
#ifndef ETH_PORT_CLOCK_CHECK
#define ETH_PORT_CLOCK_CHECK        (1)
#endif

#if (ETH_PORT_CLOCK_CHECK == 0)

/* MISRA deviation: Rule 1.2 (language extension). #warning is not ISO C. It
 * is used anyway because a silently disabled safety check is exactly the
 * failure this file is trying to prevent, and a diagnostic on every single
 * build is the loudest thing available at compile time. */
#warning "ETH_PORT_CLOCK_CHECK=0: EMAC timing constants are NOT verified"

#else

/**
 * \brief FIRC output frequency.
 *
 * Fixed by the silicon at 48 MHz; the data sheet quotes no trim range that
 * would move it far enough to matter here, and its clocking option D (FIRC)
 * gives CORE_CLK = 48 MHz, which is where #ETH_PORT_CORE_CLOCK_HZ came from
 * in the first place.
 */
#define ETH_PORT_FIRC_HZ            (48000000UL)

/**
 * \brief MUX_0_CSS.SELSTAT value that means "still on the FIRC".
 *
 * The S32K344 SVD enumerates only two sources for this mux: clk_src_0 = FIRC
 * and clk_src_8 = PLL_PHI0_CLK. 0 is also the reset value.
 */
#define ETH_PORT_CGM_MUX0_SRC_FIRC  (0UL)

/* The register block this check reads must be the one the SVD describes.
 * Same reasoning as the IP_EMAC_BASE assertion above. */
ETH_STATIC_ASSERT(IP_MC_CGM_BASE == 0x402D8000UL, mc_cgm_base);

/* Eth_Port_Mux0OutputHz() decodes both dividers with the DC_0 field macros.
 * That is only legitimate while the two registers share a layout, which
 * S32K344_Regs.h states independently for each. */
ETH_STATIC_ASSERT(MC_CGM_MUX_0_DC_0_DIV_MASK == MC_CGM_MUX_0_DC_1_DIV_MASK,
                  mux0_div_mask);
ETH_STATIC_ASSERT(MC_CGM_MUX_0_DC_0_DIV_SHIFT == MC_CGM_MUX_0_DC_1_DIV_SHIFT,
                  mux0_div_shift);
ETH_STATIC_ASSERT(MC_CGM_MUX_0_DC_0_DE_MASK == MC_CGM_MUX_0_DC_1_DE_MASK,
                  mux0_de_mask);

/* A zero or sub-megahertz clock would make ETH_PORT_CYCLES_PER_US degenerate
 * and every delay meaningless. Catch a mistyped -D at compile time. */
ETH_STATIC_ASSERT(ETH_PORT_CORE_CLOCK_HZ >= ETH_PORT_US_PER_SECOND,
                  core_clock_sane);
ETH_STATIC_ASSERT(ETH_PORT_CSR_CLOCK_HZ >= ETH_PORT_US_PER_SECOND,
                  csr_clock_sane);

/**
 * \brief What the last clock-tree check saw, for a debugger to read.
 *
 * A failed check reaches the operator as one red LED and one enumerator,
 * neither of which says which register was wrong. These are the raw words
 * behind the verdict, so that a bring-up can tell "someone brought a PLL up"
 * from "someone changed a divider" without single-stepping the check.
 *
 * \note MISRA deviation: Rule 2.2 (dead code) can be read as covering stores
 *       that nothing in this program loads. They are not dead - the reader is
 *       a debugger - which is also why the object is volatile: the stores
 *       must survive optimisation.
 */
typedef struct
{
    uint32_t mux0Css;   /**< MC_CGM MUX_0_CSS as read.                     */
    uint32_t mux0Dc0;   /**< MC_CGM MUX_0_DC_0 as read.                    */
    uint32_t mux0Dc1;   /**< MC_CGM MUX_0_DC_1 as read.                    */
    uint32_t coreHz;    /**< Core clock derived from them; 0 if stopped.   */
    uint32_t csrHz;     /**< CSR clock derived from them; 0 if stopped.    */
} Eth_Port_ClockSnapshotType;

/** \brief Evidence for the most recent Eth_Port_CheckClockTree() verdict. */
static volatile Eth_Port_ClockSnapshotType Eth_Port_ClockSnapshot;

/**
 * \brief Frequency at one MUX_0 divider output, given a FIRC-rooted mux.
 *
 * \param[in] dcValue Contents of a MUX_0_DC_n register.
 * \return Output frequency in Hz, or 0 when the divider is disabled.
 *
 * The DIV field encodes (divider - 1), so the smallest possible divider is
 * one and a MUX_0 output can never be faster than its source. That is the
 * property the caller's safety argument rests on.
 */
static uint32_t Eth_Port_Mux0OutputHz(uint32_t dcValue)
{
    uint32_t hz = 0UL;
    uint32_t divider;

    if ((dcValue & MC_CGM_MUX_0_DC_0_DE_MASK) != 0UL)
    {
        divider = ((dcValue & MC_CGM_MUX_0_DC_0_DIV_MASK) >>
                   MC_CGM_MUX_0_DC_0_DIV_SHIFT) + 1UL;
        hz = (uint32_t)ETH_PORT_FIRC_HZ / divider;
    }

    return hz;
}

/**
 * \brief Prove the clock tree still matches the declared timing constants.
 *
 * \retval ETH_OK         MUX_0 is rooted on the FIRC and both dividers give
 *                        exactly the declared frequencies.
 * \retval ETH_E_TIMEOUT  A clock switch or a divider update was still in
 *                        progress after #ETH_PORT_HW_SPIN_LIMIT reads, so no
 *                        stable configuration could be observed.
 * \retval ETH_E_HARDWARE The tree has been changed. The constants in this
 *                        file are now fiction, and the MAC is not brought up.
 *
 * \details
 * What is checked, and why it is enough:
 *
 *  - MUX_0_CSS.SELSTAT must still read #ETH_PORT_CGM_MUX0_SRC_FIRC. This is
 *    the load-bearing test. A MUX_0 divider can only divide, so while the
 *    root is the FIRC neither the core nor AIPS_PLAT_CLK can exceed 48 MHz -
 *    and both consumers of these constants are safe against over-declaration
 *    and unsafe only against under-declaration. A delay computed for a
 *    faster core than the CPU really has merely runs long; an MDC divider
 *    computed for a faster CSR clock merely runs MDC slow. The dangerous
 *    case is therefore precisely "something raised the clock", and the only
 *    way to raise it past the FIRC is to move this mux off the FIRC.
 *
 *  - MUX_0_DC_0 and MUX_0_DC_1 must yield exactly the declared frequencies,
 *    so the constants are right rather than merely not-too-low. DC_0 carries
 *    CORE_CLK and DC_1 carries AIPS_PLAT_CLK, the clock the EQOS CSR
 *    interface runs from. The mapping is corroborated by the SVD reset
 *    values - DC_0 and DC_1 reset to divide-by-one and DC_2 to
 *    divide-by-two, matching the documented reset relationship
 *    AIPS_SLOW_CLK = AIPS_PLAT_CLK / 2. It is not load-bearing either: both
 *    are compared against their own constant, so if the two were the other
 *    way round the verdict would not change while the declared frequencies
 *    are equal, and would fail loudly rather than pass wrongly if they were
 *    not.
 *
 * What is deliberately NOT attempted is deriving a frequency once the mux has
 * been switched to PLL_PHI0_CLK. That needs the PLL's own dividers AND the
 * frequency of the crystal feeding it, and the crystal is a board fact that
 * no register reports. Inventing it would defeat the purpose of this
 * function, so a non-FIRC source is simply reported as a failure and the
 * integrator is pointed at #ETH_PORT_CLOCK_CHECK.
 *
 * MC_ME is not consulted. On this part MC_ME gates clocks to partitions; it
 * does not set their rate. Everything that decides a frequency is in MC_CGM.
 *
 * \note MC_CGM is always clocked, so this runs correctly before the MC_ME
 *       gating sequence below it has enabled anything.
 *
 * \note Bounded by construction. The two waits use the same spin limit as the
 *       rest of the file and give up with ETH_E_TIMEOUT; nothing else in here
 *       loops at all.
 *
 * \note Both failures reuse codes that already exist. Eth_Types.h belongs to
 *       the whole stack, and a dedicated enumerator for one port's clock
 *       check is not worth widening a shared contract for;
 *       #Eth_Port_ClockSnapshot carries the detail instead.
 */
static Eth_ReturnType Eth_Port_CheckClockTree(void)
{
    Eth_ReturnType result;
    uint32_t       css;
    uint32_t       dc0;
    uint32_t       dc1;
    uint32_t       coreHz;
    uint32_t       csrHz;

    /* Read nothing until the mux is quiescent: SELSTAT and the dividers are
     * only meaningful once no switch and no divider update is outstanding. */
    result = Eth_Port_WaitClear(&IP_MC_CGM->MUX_0_CSS,
                                MC_CGM_MUX_0_CSS_SWIP_MASK);

    if (result == ETH_OK)
    {
        result = Eth_Port_WaitClear(&IP_MC_CGM->MUX_0_DIV_UPD_STAT,
                                    MC_CGM_MUX_0_DIV_UPD_STAT_DIV_STAT_MASK);
    }

    if (result == ETH_OK)
    {
        /* Sampled once into locals, so the verdict below and the snapshot
         * that explains it cannot describe two different reads of the same
         * volatile register. */
        css = IP_MC_CGM->MUX_0_CSS;
        dc0 = IP_MC_CGM->MUX_0_DC_0;
        dc1 = IP_MC_CGM->MUX_0_DC_1;

        coreHz = Eth_Port_Mux0OutputHz(dc0);
        csrHz  = Eth_Port_Mux0OutputHz(dc1);

        Eth_Port_ClockSnapshot.mux0Css = css;
        Eth_Port_ClockSnapshot.mux0Dc0 = dc0;
        Eth_Port_ClockSnapshot.mux0Dc1 = dc1;
        Eth_Port_ClockSnapshot.coreHz  = coreHz;
        Eth_Port_ClockSnapshot.csrHz   = csrHz;

        if (((css & MC_CGM_MUX_0_CSS_SELSTAT_MASK) >>
             MC_CGM_MUX_0_CSS_SELSTAT_SHIFT) != ETH_PORT_CGM_MUX0_SRC_FIRC)
        {
            /* Someone brought a PLL up. Every delay in this file is now
             * short by the ratio, and the PHY reset hold is a hard minimum. */
            result = ETH_E_HARDWARE;
        }
        else if (coreHz != (uint32_t)ETH_PORT_CORE_CLOCK_HZ)
        {
            /* Still on the FIRC, so the real core clock is slower than
             * declared rather than faster - survivable, but the constant is
             * now a lie and the next person to trust it will not be so
             * lucky. Correct it rather than let it rot. */
            result = ETH_E_HARDWARE;
        }
        else if (csrHz != (uint32_t)ETH_PORT_CSR_CLOCK_HZ)
        {
            /* Same, for the clock that sets the MDC divider. */
            result = ETH_E_HARDWARE;
        }
        else
        {
            /* Tree is where the constants say it is. */
        }
    }

    return result;
}

#endif /* ETH_PORT_CLOCK_CHECK */

/** \} */ /* EthPortS32K344_ClockCheck */

/* ====================================================================== */
/* Eth_Port.h implementation                                              */
/* ====================================================================== */

/**
 * \brief Enable the EMAC peripheral clock through MC_ME.
 *
 * \retval ETH_OK         The EMAC clock is running.
 * \retval ETH_E_TIMEOUT  MC_ME did not retire the update, the clock never
 *                        reported itself as running, or MC_CGM never settled.
 * \retval ETH_E_HARDWARE The clock tree no longer matches the frequencies
 *                        this port times against. Nothing was enabled.
 *
 * \details
 * The first thing this does is refuse the job if the premise is false.
 * Eth_Port_CheckClockTree() confirms the core and CSR clocks really are
 * #ETH_PORT_CORE_CLOCK_HZ and #ETH_PORT_CSR_CLOCK_HZ before a single register
 * is written. Bringing the MAC up on constants the silicon contradicts would
 * shorten every delay in this file by the ratio the clock moved, the PHY
 * reset hold included, and would fail later, intermittently, and somewhere
 * else. Failing here instead costs one enumerator at bring-up.
 *
 * MC_ME does not act on a clock-gating change the moment it is written.
 * Enables are staged and then committed as one atomic "process update":
 *
 *   1. PRTN2_PCONF.PCE           - allow partition 2 to be clocked at all.
 *   2. PRTN2_COFB1_CLKEN bit 0   - request the EMAC's clock specifically.
 *   3. PRTN2_PUPD.PCUD           - mark the partition's config as changed.
 *   4. CTL_KEY = 0x5AF0, 0xA50F  - commit. Nothing above takes effect until
 *                                  this exact pair is written consecutively.
 *   5. Poll PRTN2_PUPD.PCUD      - hardware clears it when the update has
 *                                  been absorbed.
 *   6. Poll PRTN2_COFB1_STAT     - the clock is only actually running once
 *                                  the status bit reads back set.
 *
 * Step 6 is what makes this function worth its return value. Steps 1-3 always
 * "succeed" whether or not the clock exists, so without the status read the
 * caller would learn nothing.
 *
 * \warning An EMAC whose clock is off is by a wide margin the most common
 *          cause of a bring-up where every single MDIO read times out. The
 *          MAC register block answers reads with zeros rather than faulting,
 *          so MAC_MDIO_Address.GB never clears, and the symptom is identical
 *          to a broken MDIO bus, an unpowered PHY, or a wrong pad mux. If
 *          this function returns anything other than ETH_OK, stop and fix it
 *          before looking at a scope - nothing downstream can work.
 *
 * \note This enables the CSR/register clock only, which is all MDIO needs.
 *       The EMAC's transmit, receive and timestamp clocks are selected
 *       separately in MC_CGM (MUX_7/8/9 on this part) and are NOT touched
 *       here: the selector encodings were not independently verified for this
 *       project, and writing an unverified value would be worse than leaving
 *       a documented gap. MDIO will work without them; moving frames will
 *       not. See the note in the integration documentation.
 *
 * \post Safe to call more than once; the sequence is idempotent.
 */
Eth_ReturnType Eth_Port_EnableMacClock(void)
{
    Eth_ReturnType result;

#if (ETH_PORT_CLOCK_CHECK != 0)
    /* Before anything is switched on, and before the first Eth_Port_DelayUs()
     * anywhere above this layer, establish that the clock this file times
     * everything against is the clock the silicon is actually running. */
    result = Eth_Port_CheckClockTree();
#else
    result = ETH_OK;
#endif

    if (result == ETH_OK)
    {
        IP_MC_ME->PRTN2_PCONF |= MC_ME_PRTN2_PCONF_PCE_MASK;
        /* Read-modify-write, not a plain store: COFB set 1 of this partition
         * also gates the high LPUARTs, LPSPI_4/5, QuadSPI and SAI_1.
         * Overwriting the register would silently switch off whatever else
         * the application had already brought up. */
        IP_MC_ME->PRTN2_COFB1_CLKEN |= ETH_PORT_MCME_EMAC_MASK;

        /* PCUD is the only field in this register and is cleared by hardware
         * when the update retires, so it is written outright rather than
         * OR-ed - that way a stale pending request cannot be re-armed by
         * accident. */
        IP_MC_ME->PRTN2_PUPD = MC_ME_PRTN2_PUPD_PCUD_MASK;

        /* The two key writes must not be separated by any other MC_ME access;
         * MC_ME discards the sequence if it is interrupted, and the enable
         * then silently does not happen. */
        IP_MC_ME->CTL_KEY = (uint32_t)ETH_PORT_MCME_KEY_UNLOCK;
        IP_MC_ME->CTL_KEY = (uint32_t)ETH_PORT_MCME_KEY_COMMIT;

        /* Make sure both key writes have actually left the core before the
         * handshake is polled, or the first poll can observe the pre-commit
         * state and the loop can exit for the wrong reason. */
        Eth_Port_Dsb();

        result = Eth_Port_WaitClear(&IP_MC_ME->PRTN2_PUPD,
                                    MC_ME_PRTN2_PUPD_PCUD_MASK);
    }

    if (result == ETH_OK)
    {
        result = Eth_Port_WaitSet(&IP_MC_ME->PRTN2_STAT,
                                  MC_ME_PRTN2_STAT_PCS_MASK);
    }

    if (result == ETH_OK)
    {
        result = Eth_Port_WaitSet(&IP_MC_ME->PRTN2_COFB1_STAT,
                                  ETH_PORT_MCME_EMAC_MASK);
    }

    /* NOTE: the EMAC's functional clocks are NOT selected here. They are
     * sourced from the RMII reference clock, which physically arrives on a
     * pad, so the selection cannot succeed until that pad is muxed. It is
     * done at the end of Eth_Port_ConfigurePins() instead. */

    if (result == ETH_OK)
    {
        /* Order the clock-enable against the caller's first MAC register
         * access, which otherwise may be issued while the gate is still
         * opening. */
        Eth_Port_Dsb();
    }

    return result;
}

/**
 * \brief Configure every pad carrying an RMII or MDIO signal.
 *
 * \retval ETH_OK          Pads and input muxes accepted the configuration.
 * \retval ETH_E_HARDWARE  The MDIO pad or its IMCR did not read back as
 *                         written, which means SIUL2 is not responding.
 *
 * \details
 * The pad table itself lives in Eth_Pinmux.h next to the schematic evidence
 * that produced it, and is applied here by Eth_Pinmux_Init() rather than
 * restated, so there is exactly one copy of every MSCR and IMCR value.
 *
 * \par ORDERING IS NOT COSMETIC - RECEIVE PADS MUST BE CONFIGURED FIRST
 * The KSZ8091 samples its configuration straps at the instant its reset is
 * released, and the strap pins are shared with the receive-side signals the
 * MAC also uses. On this board PHYAD is strapped low through a 1.0 K
 * pull-down so that the PHY answers at MDIO address 0. If the MCU were
 * driving those pads while reset went away, the PHY would latch a different
 * address - and every subsequent MDIO access would return nothing, which on
 * a scope is indistinguishable from a dead PHY, a floating MDIO line, or a
 * missing peripheral clock. The receive pads are therefore programmed as
 * pure inputs (IBE set, SSS left at 0, OBE clear) BEFORE anything else, and
 * the PHY reset line is parked low before its own pad becomes an output, so
 * that the straps cannot be disturbed no matter when the caller chooses to
 * release reset.
 *
 * \par Why the receive pads carry no MSCR.SSS
 * MSCR.SSS is three bits wide on this part. Input signals are not selected by
 * the pad at all; they are selected from the peripheral end by an IMCR. The
 * function-list positions printed on the pinout sheets (8, 9, ...) are
 * documentation ordering and do not fit the field - writing one truncates to
 * its low three bits and quietly selects an unrelated function.
 *
 * \post The PHY is held in reset. Call Eth_Port_SetPhyReset(false) to release
 *       it once the required hold time has elapsed.
 */
Eth_ReturnType Eth_Port_ConfigurePins(void)
{
    Eth_ReturnType result = ETH_OK;
    const uint32_t mdioExpected = ETH_PAD_BIDIR(ETH_PIN_MDIO_SSS);
    uint32_t       mdioPad;

    /* Park the reset line low before its pad is allowed to drive, so the pin
     * cannot glitch high and release the PHY while the receive pads are still
     * unconfigured. GPDO reads zero out of reset, but relying on a reset
     * value that a previous boot may have changed is how re-init bugs start. */
    Eth_Port_GpdoWrite(ETH_PIN_PHY_RESET_MSCR, ETH_PORT_GPDO_LOW);

    /* Receive pads and their IMCRs first, then the driven pads. See above. */
    Eth_Pinmux_Init();

    Eth_Port_Dsb();

    /*
     * Read back the MDIO pad rather than assuming the writes landed. MDIO is
     * chosen deliberately: it is the first signal a bring-up exercises, it is
     * the only one that needs both the output mux and the input path, and a
     * failure here explains a symptom the MDIO layer would otherwise report
     * as a PHY fault. Only the bits this port sets are compared - reserved
     * bits are not guaranteed to read back as written.
     */
    mdioPad = IP_SIUL2->MSCR[ETH_PIN_MDIO_MSCR];

    if ((mdioPad & mdioExpected) != mdioExpected)
    {
        result = ETH_E_HARDWARE;
    }
    /* The SSS field is compared for equality, not just for its set bits: on
     * PTD16 the neighbouring encoding 3 is LPSPI0_SIN, not MDIO, and that
     * mistake yields 0xFFFF on every MDIO read with nothing else to go on. */
    else if (ETH_MSCR_SSS(mdioPad) != (uint32_t)ETH_PIN_MDIO_SSS)
    {
        result = ETH_E_HARDWARE;
    }
    else if ((IP_SIUL2->IMCR[ETH_IMCR_MDIO] & SIUL2_IMCR_SSS_MASK) !=
             (uint32_t)ETH_IMCR_SSS_MDIO)
    {
        result = ETH_E_HARDWARE;
    }
    else
    {
        /* Configuration verified. */
    }

    /*
     * Only now can the EMAC functional clocks be selected.
     *
     * ORDERING IS NOT ARBITRARY. The source those muxes need,
     * EMAC_RMII_TX_CLK, is the 50 MHz RMII reference arriving on the REF_CLK
     * pad. Until that pad is muxed as an input and routed by its IMCR, the
     * source does not exist, and MC_CGM will not lock to a dead clock: the
     * switch retires with SELSTAT reading 0 instead of the requested 0x18.
     *
     * Observed directly. Calling this from Eth_Port_EnableMacClock(), which
     * runs before the pads are configured, leaves SELSTAT at 0; moving the
     * call to here, after Eth_Pinmux_Init(), makes the same write succeed.
     */
    if (result == ETH_OK)
    {
        result = Eth_Port_SelectEmacClocks();
    }

    return result;
}

/**
 * \brief Select MII or RMII at the SoC level.
 *
 * \param[in] mode #ETH_MII_MODE_MII or #ETH_MII_MODE_RMII.
 * \retval ETH_OK         Selection applied and read back.
 * \retval ETH_E_PARAM    \p mode is not a recognised value.
 * \retval ETH_E_HARDWARE The bit did not read back as written.
 *
 * \details
 * The DWC_EQOS block has no interface-mode bit of its own. On the S32K344 the
 * choice sits in the Device Configuration Module: DCM_GPR.DCMRWF1 bit 7,
 * RMII_MII_SEL, where 0 selects MII and 1 selects RMII. The FRDM-A-S32K344
 * wires a KSZ8091RNDIA in RMII with a free-running 50 MHz reference, so RMII
 * is the correct setting on this board.
 *
 * \warning Getting this wrong produces the most misleading failure in the
 *          whole bring-up: auto-negotiation completes, the PHY reports a link
 *          at 100 Mbit/s full duplex, the link LED is on - and not one frame
 *          ever crosses in either direction, because the MAC and the PHY
 *          disagree about how many data lines there are and how fast they
 *          clock.
 *
 * \note DCMRWF1 holds unrelated configuration (CAN timestamping, FCCU
 *       software faults, supply monitoring), so this is a read-modify-write.
 *       Storing a whole word here would clear settings other drivers own.
 *
 * \pre Must be called before the MAC is taken out of reset. The EQOS samples
 *      the interface type during its own reset sequence; changing it
 *      afterwards has no effect until the MAC is reset again.
 */
Eth_ReturnType Eth_Port_SetMiiMode(Eth_MiiModeType mode)
{
    Eth_ReturnType result = ETH_OK;
    uint32_t       reg;
    uint32_t       expected = 0UL;

    if (mode == ETH_MII_MODE_RMII)
    {
        expected = DCM_GPR_DCMRWF1_RMII_MII_SEL_MASK;
    }
    else if (mode == ETH_MII_MODE_MII)
    {
        expected = 0UL;
    }
    else
    {
        result = ETH_E_PARAM;
    }

    if (result == ETH_OK)
    {
        reg = IP_DCM_GPR->DCMRWF1;
        reg &= ~DCM_GPR_DCMRWF1_RMII_MII_SEL_MASK;
        reg |= expected;
        IP_DCM_GPR->DCMRWF1 = reg;

        Eth_Port_Dsb();

        if ((IP_DCM_GPR->DCMRWF1 & DCM_GPR_DCMRWF1_RMII_MII_SEL_MASK) !=
            expected)
        {
            result = ETH_E_HARDWARE;
        }
    }

    return result;
}

/**
 * \brief Assert or release the PHY reset.
 *
 * \param[in] asserted true holds the PHY in reset, false releases it.
 *
 * \details
 * PTE21 (MSCR 149) is not wired to the PHY. It is one input of U15, a
 * NC7SZ08L6X single AND gate whose other input is RESET_MCU; the gate output
 * drives the KSZ8091's active-low RST pin. The PHY is therefore held in reset
 * while EITHER input is low, and PTE21 must be driven HIGH to release it.
 *
 * That inversion is the reason this function exists rather than the caller
 * poking a GPIO: "asserted" here means the abstract intent, and the port
 * translates it. A caller that assumed active-low and drove the pin low to
 * release would hold the PHY in reset forever, and the failure looks like a
 * PHY that never answers MDIO.
 *
 * \pre Eth_Port_ConfigurePins() must have run, so that the pad is a GPIO
 *      output and, critically, the receive-side strap pins are already
 *      configured as inputs. The KSZ8091 latches PHYAD and PME_EN on the
 *      rising edge of its reset - releasing reset before the pads are settled
 *      moves the PHY off MDIO address 0.
 *
 * \note The KSZ8091 datasheet requires reset held for at least 500 us, and a
 *       further settling period after release before SMI accesses are
 *       reliable. Those waits belong to the caller (see
 *       ETH_CFG_PHY_RESET_HOLD_US and ETH_CFG_PHY_RESET_WAIT_US), not here,
 *       because the port has no business imposing a policy timeout.
 */
void Eth_Port_SetPhyReset(bool asserted)
{
    if (asserted)
    {
        /* Low into the AND gate forces its output low: PHY held in reset. */
        Eth_Port_GpdoWrite(ETH_PIN_PHY_RESET_MSCR, ETH_PORT_GPDO_LOW);
    }
    else
    {
        /* High lets RESET_MCU (already high by this point) through. */
        Eth_Port_GpdoWrite(ETH_PIN_PHY_RESET_MSCR, ETH_PORT_GPDO_HIGH);
    }

    /* The caller's next act is usually a timed wait against the datasheet's
     * reset specification; make sure the pin has actually changed before that
     * clock starts. */
    Eth_Port_Dsb();
}

/**
 * \brief Base address of the EMAC register block.
 *
 * \return 0x40480000 on the S32K344.
 *
 * \note Returned as an integer rather than a pointer on purpose: the MAC
 *       driver is generic DWC_EQOS code and must not be made to depend on
 *       any device header's EMAC layout. A compile-time assertion in this
 *       file ties the value to 0x40480000 so the two cannot drift apart.
 */
uint32_t Eth_Port_GetMacBase(void)
{
    return (uint32_t)IP_EMAC_BASE;
}

/**
 * \brief Frequency of the clock feeding the MAC CSR interface.
 *
 * \return #ETH_PORT_CSR_CLOCK_HZ.
 *
 * \details
 * Used solely to choose MAC_MDIO_Address.CR, the divider that produces MDC
 * from the CSR clock, so that MDC stays inside the 2.5 MHz ceiling of IEEE
 * 802.3 clause 22.
 *
 * \note If the clock tree is ever reconfigured - a PLL brought up, MC_CGM
 *       MUX_0_DC_1 reprogrammed, a different reset source selected - this
 *       value becomes wrong and MUST be corrected, either by editing
 *       #ETH_PORT_CSR_CLOCK_HZ or by passing -DETH_PORT_CSR_CLOCK_HZ from the
 *       build. The full reasoning, including which direction of error is
 *       safe, is documented on the macro.
 */
uint32_t Eth_Port_GetCsrClockHz(void)
{
    return (uint32_t)ETH_PORT_CSR_CLOCK_HZ;
}

/**
 * \brief Busy-wait for at least \p usec microseconds.
 *
 * \param[in] usec Microseconds to wait. Zero returns immediately.
 *
 * \details
 * Uses the Cortex-M7 DWT cycle counter when it is available, which is exact
 * to a cycle, and falls back to a deliberately over-long software loop when
 * it is not. The delay is taken in slices of at most
 * #ETH_PORT_DELAY_CHUNK_US so that the microseconds-to-cycles multiply cannot
 * overflow 32 bits and so that each measured interval stays far shorter than
 * the counter's wrap period.
 *
 * \note This always waits at least as long as asked and may wait longer.
 *       Every caller in this stack is either a datasheet minimum (PHY reset
 *       hold) or a poll interval, and both tolerate overshoot. None tolerate
 *       undershoot.
 *
 * \warning The conversion depends on #ETH_PORT_CORE_CLOCK_HZ. If the core
 *          clock is raised without updating it, every delay shortens by the
 *          same ratio and the PHY reset pulse can fall below its 500 us
 *          minimum - which produces a PHY that works on some boards, at some
 *          temperatures.
 */
void Eth_Port_DelayUs(uint32_t usec)
{
    uint32_t remaining = usec;
    uint32_t slice;
    uint32_t cycles;
    uint32_t start;

    while (remaining > 0UL)
    {
        if (remaining > ETH_PORT_DELAY_CHUNK_US)
        {
            slice = (uint32_t)ETH_PORT_DELAY_CHUNK_US;
        }
        else
        {
            slice = remaining;
        }

        cycles = slice * (uint32_t)ETH_PORT_CYCLES_PER_US;

        if (Eth_Port_DwtAvailable())
        {
            start = Eth_Port_RegRead(ETH_PORT_DWT_CYCCNT);

            /* Unsigned subtraction, so a counter wrap inside the interval
             * still yields the correct elapsed count. This is why slices are
             * capped well below the wrap period. */
            while ((Eth_Port_RegRead(ETH_PORT_DWT_CYCCNT) - start) < cycles)
            {
                /* Spin. */
            }
        }
        else
        {
            Eth_Port_SpinCycles(cycles);
        }

        remaining -= slice;
    }
}

/**
 * \brief Make CPU writes in a buffer visible to the DMA.
 *
 * \param[in] addr First octet of the region. NULL is accepted and ignored.
 * \param[in] size Region length in octets. Zero is accepted and ignored.
 *
 * \details
 * Cleans (writes back) each L1 data cache line covering the region using
 * DCCMVAC, to the point of coherency, so that a descriptor or frame the CPU
 * has just written is in memory by the time the EMAC's DMA reads it. Without
 * this, a freshly written transmit descriptor can sit in the cache while the
 * DMA reads the stale memory behind it, and the symptom is a transmit engine
 * that appears to work but sends nothing, or sends the previous frame.
 *
 * \pre \p addr should be 32-byte aligned and \p size a multiple of 32. This
 *      is not enforced, because the operation is safe if it is violated - a
 *      clean writes back data that was already correct - but see the warning
 *      on Eth_Port_CacheInvalidate(), where the same misalignment destroys
 *      data.
 *
 * \note A no-op when the data cache is disabled, and harmless when the region
 *       is mapped non-cacheable by the MPU. It still has to be correct: the
 *       layers above are written as though caching is always on, so that a
 *       later change to the memory map cannot introduce a coherency bug in
 *       code nobody re-examines.
 */
void Eth_Port_CacheFlush(const void *addr, uint32_t size)
{
    Eth_Port_CacheMaintain((uint32_t)ETH_PORT_SCB_DCCMVAC, addr, size);
}

/**
 * \brief Discard any cached copy so DMA writes become visible to the CPU.
 *
 * \param[in] addr First octet of the region. NULL is accepted and ignored.
 * \param[in] size Region length in octets. Zero is accepted and ignored.
 *
 * \details
 * Invalidates each L1 data cache line covering the region using DCIMVAC, so
 * that the next read of a receive descriptor or a received frame comes from
 * memory rather than from a copy the CPU cached before the DMA wrote there.
 *
 * \warning DCIMVAC DISCARDS a dirty line - it does not write it back. The
 *          operation works on whole 32-byte lines, and this function rounds
 *          the start address down and the end up so no part of the region is
 *          missed. The consequence is that any unrelated variable sharing a
 *          line with the region is discarded too, and if the CPU had written
 *          it and that write was still only in the cache, it is silently
 *          lost. This is why the descriptor rings and DMA buffers MUST be
 *          32-byte aligned and padded to a 32-byte multiple, and must not
 *          share a line with anything else - ETH_CFG_BUFFER_SIZE is a
 *          multiple of 32 for exactly this reason. The resulting corruption
 *          appears far from its cause, in whatever variable happened to be
 *          placed next to the ring by the linker.
 *
 * \pre \p addr 32-byte aligned, \p size a multiple of 32, region exclusively
 *      owned by the driver.
 */
void Eth_Port_CacheInvalidate(const void *addr, uint32_t size)
{
    Eth_Port_CacheMaintain((uint32_t)ETH_PORT_SCB_DCIMVAC, addr, size);
}

/* ======================================================================== */
/* Interrupt-mode support                                                   */
/*                                                                          */
/* Compiled only when ETH_CFG_ENABLE_RX_INTERRUPT is set. The guarded block */
/* at the end of Eth_Port.h explains why all of this lives in the port and  */
/* not in the MAC driver: not one item below is a property of the DWC_EQOS. */
/* The interrupt number, the vector's name, the interrupt controller, the   */
/* sleep instruction and the timer are all facts about the microcontroller  */
/* wrapped around the MAC.                                                  */
/*                                                                          */
/* Nothing here uses CMSIS. The registers are named by absolute address and */
/* the three instructions that have no C spelling are emitted inline, in    */
/* the same style as Eth_Port_Dsb() above, so the file needs no core header */
/* from anyone: every address it touches is defined in this project.        */
/* ======================================================================== */
#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)

/**
 * \brief EMAC receive interrupt number on this part.
 *
 * \details
 * The S32K344 gives the EMAC four interrupt lines - 105 common, 106
 * transmit, 107 receive, 108 safety - and a receive completion on ANY DMA
 * channel raises 107: both receive channels share the one vector.
 *
 * That is a fact about this microcontroller, not about the DWC_EQOS, which
 * is why it lives in the port. It is proved on every boot by
 * Eth_SelfTestRxInterrupt() (doc/TEST_PLAN.md, Tier 0.4): the test waits on
 * a flag that only ENET_2_Handler() can set, and that handler is reachable
 * only through vector 16 + 107.
 */
#define ETH_PORT_EMAC_RX_IRQ        (107UL)

/**
 * \brief Write an 8-bit memory-mapped register named by absolute address.
 *
 * \param[in] address Absolute register address. Need NOT be word aligned.
 * \param[in] value   Value to store.
 *
 * \details
 * Exists for the NVIC priority array, which holds one byte per interrupt and
 * so puts most interrupts at an address no 32-bit store can reach. The
 * System Control Space is Strongly-Ordered memory, in which an unaligned
 * access is a fault rather than something the core quietly fixes up - so
 * this is not a tidiness preference. A word store to an odd address here
 * takes an exception.
 *
 * \note MISRA deviation: Rule 11.4, as for Eth_Port_RegRead().
 */
static void Eth_Port_RegWrite8(uint32_t address, uint8_t value)
{
    *(volatile uint8_t *)address = value;
}

/** \brief NVIC Interrupt Set-Enable, register 0. One bit per interrupt. */
#define ETH_PORT_NVIC_ISER0         (0xE000E100UL)

/** \brief NVIC Interrupt Clear-Enable, register 0. */
#define ETH_PORT_NVIC_ICER0         (0xE000E180UL)

/** \brief NVIC Interrupt Clear-Pending, register 0. */
#define ETH_PORT_NVIC_ICPR0         (0xE000E280UL)

/** \brief NVIC Interrupt Priority, byte 0. One BYTE per interrupt. */
#define ETH_PORT_NVIC_IPR0          (0xE000E400UL)

/** \brief Word within an NVIC bitmap array holding \p irq. */
#define ETH_PORT_NVIC_WORD(irq)     (((uint32_t)(irq)) >> 5U)

/** \brief Bit within that word for \p irq. */
#define ETH_PORT_NVIC_BIT(irq)      (1UL << (((uint32_t)(irq)) & 31U))

/** \brief Priority bits the S32K344's NVIC implements (the top 4 of 8). */
#define ETH_PORT_NVIC_PRIO_BITS     (4U)

/**
 * \brief Priority given to the receive vector: the least urgent available.
 *
 * \details
 * On ARM a numerically larger value is LESS urgent, and only the top
 * ETH_PORT_NVIC_PRIO_BITS of each byte are implemented, so the value is
 * shifted up into them. With 4 bits, 0xF0 is the gentlest setting.
 *
 * Deliberately the lowest. The handler does almost nothing, but the code it
 * pre-empts includes the Eth_Port_DelayUs() spins that time MDIO frames and
 * the KSZ8091's 500 us reset hold. Those are measured against the DWT cycle
 * counter, so an interrupt can only make them overshoot, never expire early
 * - but there is still no reason for an arriving Ethernet frame to take
 * precedence over whatever else the application is doing.
 */
#define ETH_PORT_EMAC_RX_PRIO       \
    ((uint32_t)(0xFFUL << (8U - (uint32_t)ETH_PORT_NVIC_PRIO_BITS)) & 0xFFUL)

/** \brief SysTick Control and Status. */
#define ETH_PORT_SYST_CSR           (0xE000E010UL)

/** \brief SysTick Reload Value. */
#define ETH_PORT_SYST_RVR           (0xE000E014UL)

/** \brief SysTick Current Value. */
#define ETH_PORT_SYST_CVR           (0xE000E018UL)

/** \brief SysTick counts the processor clock, not the reference clock. */
#define ETH_PORT_SYST_CLKSOURCE     (0x00000004UL)

/** \brief SysTick raises its exception when the counter reaches zero. */
#define ETH_PORT_SYST_TICKINT       (0x00000002UL)

/** \brief SysTick counter running. */
#define ETH_PORT_SYST_ENABLE        (0x00000001UL)

/** \brief Reload value giving a one-millisecond period. */
#define ETH_PORT_SYSTICK_RELOAD                                              \
    (((uint32_t)ETH_PORT_CORE_CLOCK_HZ / 1000UL) - 1UL)

/**
 * \brief The SysTick reload field is 24 bits wide.
 *
 * \details
 * At the FIRC's 48 MHz the 1 ms reload is 47999, comfortably inside it. It
 * would take a core clock above about 16.7 GHz to overflow, which cannot
 * happen - but the check costs nothing and states the limit for whoever
 * later drives this part from a PLL.
 */
ETH_STATIC_ASSERT(ETH_PORT_SYSTICK_RELOAD <= 0x00FFFFFFUL, systick_reload);

/**
 * \brief Milliseconds elapsed since Eth_Port_InitTimeBase().
 *
 * \details
 * Written only by Eth_Port_SysTickTick() and read only by
 * Eth_Port_GetTimeMs(). An aligned 32-bit load and store are single
 * instructions on Cortex-M7 and cannot tear, so the reader needs no lock.
 * \c volatile is what matters here, and not for the usual reason: without
 * it the compiler is entitled to hoist the read out of the main loop, which
 * contains a sleep and no other reason to reload the value - the loop would
 * then wait forever on a counter it had cached.
 *
 * Wraps after about 49.7 days. Every user compares intervals by unsigned
 * subtraction, for which the wrap is invisible.
 */
static volatile uint32_t Eth_Port_TickMs = 0UL;

/**
 * \brief PRIMASK as it was when Eth_Port_EnterCritical() was called.
 *
 * \details
 * Saved rather than assumed, so that a critical region entered from code
 * which already had interrupts masked does not enable them on the way out.
 * Not nestable; see the contract in Eth_Port.h.
 */
static uint32_t Eth_Port_SavedPrimask = 0UL;

/**
 * \brief Mask interrupts at the core, returning the previous PRIMASK.
 *
 * \note MISRA deviation: Rule 1.2 (language extensions), as for
 *       Eth_Port_Dsb(). PRIMASK is reachable only through MRS/MSR; there is
 *       no ISO C spelling for it.
 */
static uint32_t Eth_Port_DisableIrq(void)
{
    uint32_t previous;

    __asm volatile ("mrs %0, primask" : "=r" (previous));
    __asm volatile ("cpsid i" ::: "memory");

    return previous;
}

/**
 * \brief Unmask interrupts at the core.
 *
 * \note MISRA deviation: Rule 1.2, as above.
 */
static void Eth_Port_EnableIrq(void)
{
    __asm volatile ("cpsie i" ::: "memory");
}

/**
 * \brief Suspend the core until an interrupt is pending.
 *
 * \note MISRA deviation: Rule 1.2, as above.
 */
static void Eth_Port_Wfi(void)
{
    __asm volatile ("wfi" ::: "memory");
}

/**
 * \brief SysTick exception: advance the millisecond counter.
 *
 * \details
 * SysTick_Handler is the name both trees' startup code gives exception 15,
 * as a weak alias to the default handler, so defining it here installs it
 * with no edit to the vector table.
 *
 * The entire handler is one increment. Anything longer would be running a
 * thousand times a second to no purpose.
 */
void SysTick_Handler(void);
/* cppcheck-suppress unusedFunction ; reached from the vector table, which is
 * a table of addresses in the startup code - there is no call site anywhere
 * for the analyser to find, and there never will be. */
void SysTick_Handler(void)
{
    Eth_Port_TickMs++;
}

/**
 * \brief EMAC receive exception: hand straight over to the MAC driver.
 *
 * \details
 * ENET_2_Handler is the name startup.S gives entry 107 of the vector table,
 * declared weak and aliased to Default_Handler. Defining it here overrides
 * it at link time - confirmed by disassembling the linked image and reading
 * the word at vector index 123, which points at this function.
 *
 * \note The name must match startup.S exactly. A misspelt handler compiles
 *       and links without complaint and quietly leaves entry 107 pointing at
 *       Default_Handler; the symptom is "the interrupt never fires", with
 *       nothing wrong to see anywhere in the source.
 */
void ENET_2_Handler(void);
/* cppcheck-suppress unusedFunction ; as for SysTick_Handler - it is reached
 * only through the vector table in startup.S, which cppcheck does not read. */
void ENET_2_Handler(void)
{
    Eth_Mac_RxIrqHandler();
}

Eth_ReturnType Eth_Port_InitTimeBase(void)
{
    Eth_ReturnType result;

    /* Stopped before anything else is touched. SysTick is a core peripheral
     * and is not reset by the EMAC bring-up, so after a debugger reset that
     * left the core running it could already be counting with a different
     * reload. */
    Eth_Port_RegWrite(ETH_PORT_SYST_CSR, 0UL);
    Eth_Port_RegWrite(ETH_PORT_SYST_RVR, ETH_PORT_SYSTICK_RELOAD);

    /* A write of any value clears CVR to zero, and clears COUNTFLAG with it,
     * so a count left over from before cannot produce an immediate tick. */
    Eth_Port_RegWrite(ETH_PORT_SYST_CVR, 0UL);

    Eth_Port_TickMs = 0UL;

    /* CLKSOURCE = 1 counts the processor clock rather than the
     * implementation-defined external reference. The reference input is not
     * specified for this part, so the processor clock is the only source
     * whose rate is known here - and it is known: it is
     * ETH_PORT_CORE_CLOCK_HZ, which Eth_Port_CheckClockTree() has already
     * proved against MC_CGM rather than assumed. */
    Eth_Port_RegWrite(ETH_PORT_SYST_CSR,
                      ETH_PORT_SYST_CLKSOURCE |
                      ETH_PORT_SYST_TICKINT |
                      ETH_PORT_SYST_ENABLE);

    /* Read back rather than assume. If SysTick were unimplemented or the
     * write were dropped, every interval built on this counter would wait
     * forever and the link poll would never run - a failure that surfaces as
     * "the link never comes up", a long way from its cause. */
    if ((Eth_Port_RegRead(ETH_PORT_SYST_CSR) & ETH_PORT_SYST_ENABLE) == 0UL)
    {
        result = ETH_E_HARDWARE;
    }
    else
    {
        result = ETH_OK;
    }

    return result;
}

uint32_t Eth_Port_GetTimeMs(void)
{
    return Eth_Port_TickMs;
}

void Eth_Port_EnableRxInterrupt(void)
{
    /* Priority first. Setting it after the enable would leave a window in
     * which the vector could be taken at the reset default of zero, which on
     * ARM is the HIGHEST urgency - it would pre-empt everything the
     * application had running.
     *
     * A BYTE store, and it has to be. IPR is an array of one byte per
     * interrupt, so interrupt 107 lives at 0xE000E46B - not a word-aligned
     * address. The System Control Space is Strongly-Ordered memory, where an
     * unaligned access is architecturally a fault rather than something the
     * core fixes up, so writing this through the 32-bit Eth_Port_RegWrite()
     * does not set a wrong priority, it takes an exception.
     *
     * That failure is worth describing because of how it presents. The fault
     * lands here, inside Eth_Start(), so startResult is never assigned - and
     * ETH_OK is zero, so a zeroed diagnostic block reads back as "every stage
     * succeeded". The board looks perfectly initialised in the debugger and
     * is deaf on the wire. */
    Eth_Port_RegWrite8(ETH_PORT_NVIC_IPR0 + ETH_PORT_EMAC_RX_IRQ,
                       (uint8_t)ETH_PORT_EMAC_RX_PRIO);

    /* Anything latched while the vector was masked - during ring setup, for
     * instance - would otherwise be taken the instant it is enabled, and the
     * handler would find a status register with nothing set in it. */
    Eth_Port_RegWrite(ETH_PORT_NVIC_ICPR0 +
                          (ETH_PORT_NVIC_WORD(ETH_PORT_EMAC_RX_IRQ) * 4UL),
                      ETH_PORT_NVIC_BIT(ETH_PORT_EMAC_RX_IRQ));

    Eth_Port_RegWrite(ETH_PORT_NVIC_ISER0 +
                          (ETH_PORT_NVIC_WORD(ETH_PORT_EMAC_RX_IRQ) * 4UL),
                      ETH_PORT_NVIC_BIT(ETH_PORT_EMAC_RX_IRQ));

    /* The enable must be in effect before the caller does anything that
     * depends on interrupts being live. */
    Eth_Port_Dsb();
    Eth_Port_Isb();
}

void Eth_Port_DisableRxInterrupt(void)
{
    Eth_Port_RegWrite(ETH_PORT_NVIC_ICER0 +
                          (ETH_PORT_NVIC_WORD(ETH_PORT_EMAC_RX_IRQ) * 4UL),
                      ETH_PORT_NVIC_BIT(ETH_PORT_EMAC_RX_IRQ));

    /* Clearing an enable bit stops the vector being taken, but says nothing
     * about WHEN: the write can still be in the write buffer while the next
     * instructions execute. The barriers make the mask effective before this
     * function returns, so a caller that disables the interrupt and then
     * tears down the descriptor rings cannot have the handler run against
     * memory it has just released. ARM specifies exactly this sequence for
     * disabling an interrupt one relies on being disabled. */
    Eth_Port_Dsb();
    Eth_Port_Isb();
}

void Eth_Port_EnterCritical(void)
{
    Eth_Port_SavedPrimask = Eth_Port_DisableIrq();
}

void Eth_Port_ExitCritical(void)
{
    if (Eth_Port_SavedPrimask == 0UL)
    {
        Eth_Port_EnableIrq();
    }
}

void Eth_Port_Sleep(void)
{
    /* Entered with PRIMASK set, and that is not an obstacle: WFI wakes on
     * any interrupt that becomes pending and enabled at the NVIC, while
     * PRIMASK only stops it being TAKEN. So the core wakes here and the
     * handler actually runs a moment later, inside Eth_Port_ExitCritical().
     *
     * This is the whole reason Eth_Port_EnterCritical() masks at the core
     * rather than at the controller, and the reason the caller may test its
     * flag and sleep without a race: an interrupt arriving between the test
     * and the WFI leaves the core awake instead of asleep, which costs one
     * wasted loop pass and loses nothing. */
    Eth_Port_Wfi();
}

#endif /* ETH_CFG_ENABLE_RX_INTERRUPT */

/** \} */ /* EthPortS32K344 */
