/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Phy_Ksz8091.c
 * \brief   PHY driver for the Microchip KSZ8091RNA/RND 10/100 transceiver.
 *
 * \details
 * This module exists so that the rest of the Ethernet stack never has to know
 * which transceiver is fitted. It exports one constant vtable,
 * \ref Eth_PhyDriver_Ksz8091, containing the three operations declared in
 * Eth_Phy.h - probe, init and getLinkState. Fitting a different PHY means
 * adding another translation unit exactly like this one and pointing the
 * bring-up code at its table; nothing above changes.
 *
 * \par What it deliberately does not know
 * It does not know how MDIO is driven. The MAC owns the MDIO state machine,
 * so the accessors arrive as a \ref Eth_PhyMdioType handed in on every call.
 * It does not know the PHY's address either - that is a board fact (strapped
 * by resistors on this design) and arrives as a parameter. It does not touch
 * the PHY reset line, because on this board that line runs through an AND
 * gate with the MCU reset and is therefore port territory. The one MCU
 * dependency it does have is Eth_Port_DelayUs, which is unavoidable: a
 * clause-22 software reset can only be waited out in wall-clock time.
 *
 * \par Two traps this part sets, both handled here
 *  -# Register 0x1F bit 7 has the opposite meaning on the RND variant fitted
 *     to this board than on the RNA that most published example code targets.
 *     This driver never writes that register - see \ref Ksz8091_Init.
 *  -# BMSR bit 2, the obvious place to look for link status, is
 *     low-latching. This driver reads PHYCTRL1 bit 8 instead - see
 *     \ref Ksz8091_GetLinkState.
 *
 * \par Blocking behaviour
 * \ref Ksz8091_Init blocks only for the duration of the software reset, which
 * IEEE 802.3 bounds at 0.5 s and which this part completes in well under a
 * millisecond. It does *not* wait for auto-negotiation to finish: it starts
 * it and returns, leaving the caller to poll \ref Ksz8091_GetLinkState. That
 * keeps the several-second negotiation off the critical path of start-up and
 * out of a function that has no way to report progress.
 * \ref Ksz8091_GetLinkState performs exactly one MDIO read and never spins,
 * so it is safe to call from a periodic task.
 *
 * \par MISRA C:2012
 *  - Dir 4.6  : only fixed-width types cross an interface boundary.
 *  - Rule 8.7 / 8.9 : every function here except the exported vtable is
 *                     file-scope static.
 *  - Rule 15.5: each function has a single point of exit.
 *  - Rule 17.2: no recursion.
 *  - Rule 21.3: no dynamic memory.
 *  Individual deviations are marked inline with "MISRA deviation:".
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "Eth_Types.h"
#include "Eth_Phy.h"
#include "Eth_Port.h"
#include "Eth_Phy_Ksz8091_Regs.h"

/**
 * \defgroup EthPhyKsz8091 KSZ8091 PHY driver
 * \brief    Implementation of the \ref Eth_PhyDriverType contract for the
 *           Microchip KSZ8091RNA/RND.
 * \{
 */

/* ---------------------------------------------------------------------- */
/* Local constants                                                        */
/* ---------------------------------------------------------------------- */

/**
 * \name Auto-negotiation advertisement bits, register 0x04
 *
 * \details
 * These are IEEE 802.3 clause 28 technology-ability bits, identical on every
 * clause-22 PHY, so they are defined with the driver rather than added to
 * Eth_Phy_Ksz8091_Regs.h - that header has been verified against the KSZ8091
 * datasheet and is deliberately not edited.
 * \{
 */

/** Selector field, bits 4:0. 00001 identifies IEEE 802.3 as the protocol. */
#define KSZ_ANAR_SELECTOR_802_3      (0x0001u)

/** Advertise 10BASE-T half duplex. */
#define KSZ_ANAR_10BASET_HALF        (1u << 5)

/** Advertise 10BASE-T full duplex. */
#define KSZ_ANAR_10BASET_FULL        (1u << 6)

/** Advertise 100BASE-TX half duplex. */
#define KSZ_ANAR_100BASETX_HALF      (1u << 7)

/** Advertise 100BASE-TX full duplex. */
#define KSZ_ANAR_100BASETX_FULL      (1u << 8)

/**
 * \brief Everything this station offers the link partner: 10 and 100 Mbit/s,
 *        half and full duplex.
 *
 * \note The PAUSE capability bit (bit 10) is deliberately NOT advertised.
 *       The MAC driver in this stack neither emits nor honours PAUSE frames,
 *       and advertising the capability invites a switch to send them and
 *       then to be ignored - which shows up as sporadic loss under load and
 *       is far harder to diagnose than simply not claiming the feature.
 */
#define KSZ_ANAR_ADVERTISE           ((uint16_t)(KSZ_ANAR_SELECTOR_802_3   | \
                                                 KSZ_ANAR_10BASET_HALF    | \
                                                 KSZ_ANAR_10BASET_FULL    | \
                                                 KSZ_ANAR_100BASETX_HALF  | \
                                                 KSZ_ANAR_100BASETX_FULL))
/** \} */

/**
 * \name Software reset timing
 * \{
 */

/**
 * Microseconds between two polls of the self-clearing reset bit.
 *
 * Each poll costs a full MDIO transaction, which at the 2.5 MHz clause-22
 * ceiling already takes on the order of 25 us. A shorter interval would buy
 * no resolution and would simply hammer the management bus.
 */
#define KSZ_RESET_POLL_INTERVAL_US   (100u)

/**
 * Total time allowed for the software reset to complete, in microseconds.
 *
 * IEEE 802.3 clause 22.2.4.1.1 requires a PHY to complete the reset process
 * within 0.5 s of bit 0.15 being set, so anything longer than this is a
 * genuine fault and not slow silicon. This part is far quicker; the bound
 * exists so that a dead MDIO bus fails in half a second instead of hanging.
 */
#define KSZ_RESET_TIMEOUT_US         (500000u)

/** Poll iterations implied by the timeout and the poll interval. */
#define KSZ_RESET_POLL_LIMIT         (KSZ_RESET_TIMEOUT_US / \
                                      KSZ_RESET_POLL_INTERVAL_US)

/**
 * Microseconds to let the PHY settle after the reset bit has self-cleared,
 * before writing configuration.
 *
 * The reset bit clearing reports that the digital core has restarted; the
 * management interface is specified to be usable at that point, but a short
 * pause here costs nothing and removes a marginal case at the boundary.
 */
#define KSZ_RESET_SETTLE_US          (100u)
/** \} */

/**
 * \name MDIO bus fault patterns
 * \{
 */

/**
 * A read of all ones. The MDIO line idles high through its pull-up, so this
 * is what a read returns when no device drives a response: the PHY is absent,
 * held in reset, addressed wrongly, or MDC/MDIO are not reaching it.
 */
#define KSZ_MDIO_ALL_ONES            (0xFFFFu)

/**
 * A read of all zeros. Nothing on this PHY reads back as zero in the
 * registers this driver touches, so it means MDIO is being held low - a short
 * to ground or a pad still configured as a driven output.
 */
#define KSZ_MDIO_ALL_ZEROS           (0x0000u)
/** \} */

/** Highest legal clause-22 PHY address; the address field is five bits. */
#define KSZ_PHY_ADDR_MAX             (31u)

/** Name reported through \ref Eth_PhyDriverType::name, diagnostics only. */
#define KSZ_DRIVER_NAME              "KSZ8091RND"

/* ---------------------------------------------------------------------- */
/* Forward declarations                                                   */
/* ---------------------------------------------------------------------- */

/* Declared ahead of their definitions so that the exported vtable - the one
 * thing another module can reach - sits at the top of the file where a reader
 * looks first, rather than being buried below the implementation. */

/**
 * \brief Settling time after changing the loopback bit, microseconds.
 *
 * The transceiver re-times its datapath when the loop is made or broken.
 * Transmitting immediately afterwards can lose the first frame, which in a
 * pass/fail self test reads as a hardware fault rather than as impatience.
 */
#define KSZ_LOOPBACK_SETTLE_US      (100000U)

static Eth_ReturnType Ksz8091_ValidateArgs(const Eth_PhyMdioType *mdio,
                                           uint8_t phyAddr);
static Eth_ReturnType Ksz8091_CheckBusPattern(uint16_t value);
static bool           Ksz8091_OpModeResolved(uint32_t opMode);
static Eth_ReturnType Ksz8091_SoftReset(const Eth_PhyMdioType *mdio,
                                        uint8_t phyAddr);
static Eth_ReturnType Ksz8091_Probe(const Eth_PhyMdioType *mdio,
                                    uint8_t phyAddr);
static Eth_ReturnType Ksz8091_Init(const Eth_PhyMdioType *mdio,
                                   uint8_t phyAddr);
static Eth_ReturnType Ksz8091_SetLoopback(const Eth_PhyMdioType *mdio,
                                          uint8_t phyAddr,
                                          bool enable);
static Eth_ReturnType Ksz8091_GetLinkState(const Eth_PhyMdioType *mdio,
                                           uint8_t phyAddr,
                                           Eth_LinkStateType *state);

/* ---------------------------------------------------------------------- */
/* Exported driver table                                                  */
/* ---------------------------------------------------------------------- */

/**
 * \brief The KSZ8091 driver, as consumed through \ref Eth_PhyDriverType.
 *
 * Constant, so the linker places it in flash and no runtime code can retarget
 * a function pointer.
 */
const Eth_PhyDriverType Eth_PhyDriver_Ksz8091 =
{
    .name         = KSZ_DRIVER_NAME,
    .probe        = &Ksz8091_Probe,
    .init         = &Ksz8091_Init,
    .getLinkState = &Ksz8091_GetLinkState,
    .setLoopback  = &Ksz8091_SetLoopback
};

/* ---------------------------------------------------------------------- */
/* Helpers                                                                */
/* ---------------------------------------------------------------------- */

/**
 * \brief   Check the arguments common to every entry point.
 *
 * \param[in] mdio    MDIO accessors supplied by the MAC layer.
 * \param[in] phyAddr Clause-22 address of the PHY on the management bus.
 *
 * \return  ETH_OK when the driver may proceed.
 * \retval  ETH_E_PARAM \p mdio is NULL, one of its function pointers is NULL,
 *                      or \p phyAddr does not fit the five-bit address field.
 *
 * \note An out-of-range address is worth rejecting rather than truncating.
 *       Silently masking it to five bits would send the transaction to a
 *       different PHY, and on a bus with one device that reads back as
 *       0xFFFF - indistinguishable from a wiring fault.
 */
static Eth_ReturnType Ksz8091_ValidateArgs(const Eth_PhyMdioType *mdio,
                                           uint8_t phyAddr)
{
    Eth_ReturnType status = ETH_E_PARAM;

    if (mdio != NULL)
    {
        if ((mdio->read != NULL) &&
            (mdio->write != NULL) &&
            ((uint32_t)phyAddr <= KSZ_PHY_ADDR_MAX))
        {
            status = ETH_OK;
        }
    }

    return status;
}

/**
 * \brief   Reject the two readings that mean the management bus is broken.
 *
 * \param[in] value Raw 16-bit value returned by an MDIO read.
 *
 * \return  ETH_OK when the value could have come from a real device.
 * \retval  ETH_E_HARDWARE The bus read all ones or all zeros.
 *
 * \note This is checked before any value comparison because the two patterns
 *       diagnose different faults, and both are far more common at bring-up
 *       than the wrong PHY being fitted. All ones means nothing drove the
 *       bus; all zeros means something is holding it low. Comparing against
 *       the expected identity first would collapse both into "wrong part".
 */
static Eth_ReturnType Ksz8091_CheckBusPattern(uint16_t value)
{
    Eth_ReturnType status = ETH_OK;

    if ((value == KSZ_MDIO_ALL_ONES) || (value == KSZ_MDIO_ALL_ZEROS))
    {
        status = ETH_E_HARDWARE;
    }

    return status;
}

/**
 * \brief   Decide whether an Operation Mode Indication field names a mode.
 *
 * \param[in] opMode Bits 2:0 of PHYCTRL1, already masked.
 *
 * \return  true when the field is one of the four defined modes.
 *
 * \note Values 0, 3, 4 and 7 are not errors. 0 means auto-negotiation is
 *       still running and 3, 4 and 7 are reserved; all four mean "no result
 *       yet" and the correct response is to poll again, not to fail.
 */
static bool Ksz8091_OpModeResolved(uint32_t opMode)
{
    return ((opMode == (uint32_t)KSZ_PC1_OPMODE_10_HALF)  ||
            (opMode == (uint32_t)KSZ_PC1_OPMODE_100_HALF) ||
            (opMode == (uint32_t)KSZ_PC1_OPMODE_10_FULL)  ||
            (opMode == (uint32_t)KSZ_PC1_OPMODE_100_FULL));
}

/**
 * \brief   Issue a clause-22 software reset and wait for it to complete.
 *
 * \param[in] mdio    Validated MDIO accessors.
 * \param[in] phyAddr Validated PHY address.
 *
 * \return  ETH_OK once BMCR.RESET has cleared itself.
 * \retval  ETH_E_TIMEOUT The bit was still set after
 *                        \ref KSZ_RESET_TIMEOUT_US.
 * \retval  ETH_E_HARDWARE An MDIO transaction failed; the code from the MAC
 *                         layer is propagated unchanged.
 *
 * \pre  \p mdio and \p phyAddr have passed \ref Ksz8091_ValidateArgs.
 * \post Every register holds its power-on default, which for this board is
 *       exactly what is wanted for register 0x1F - see \ref Ksz8091_Init.
 *
 * \note The reset is polled rather than covered by a fixed delay because the
 *       standard permits up to 0.5 s and gives no minimum. A fixed delay
 *       tuned on one part is a latent failure on the next.
 *
 * \note While the core is in reset the PHY may not answer at all and the read
 *       returns 0xFFFF. That needs no special case: bit 15 of 0xFFFF is set,
 *       so the loop simply keeps waiting, which is the correct behaviour. If
 *       the bus is genuinely dead the loop ends on the timeout.
 */
static Eth_ReturnType Ksz8091_SoftReset(const Eth_PhyMdioType *mdio,
                                        uint8_t phyAddr)
{
    Eth_ReturnType status;
    uint16_t       bmcr  = 0u;
    uint32_t       tries;
    bool           done  = false;

    /* Write the reset bit alone. Every other bit in BMCR is about to be
     * overwritten by the reset itself, so there is nothing to preserve. */
    status = mdio->write(phyAddr, KSZ_REG_BMCR, (uint16_t)KSZ_BMCR_RESET);

    if (status == ETH_OK)
    {
        for (tries = 0u; (tries < KSZ_RESET_POLL_LIMIT) && (!done); tries++)
        {
            Eth_Port_DelayUs(KSZ_RESET_POLL_INTERVAL_US);

            status = mdio->read(phyAddr, KSZ_REG_BMCR, &bmcr);

            if (status != ETH_OK)
            {
                /* The management bus itself failed. Retrying cannot help and
                 * would burn the whole timeout budget, so stop and report. */
                done = true;
            }
            else if ((bmcr & (uint16_t)KSZ_BMCR_RESET) == 0u)
            {
                done = true;    /* status is already ETH_OK */
            }
            else
            {
                /* Still resetting - fall through and poll again. */
            }
        }

        if (!done)
        {
            /* The loop ran out of iterations with the last read succeeding,
             * so status would otherwise wrongly say ETH_OK. */
            status = ETH_E_TIMEOUT;
        }
    }

    return status;
}

/* ---------------------------------------------------------------------- */
/* Driver operations                                                      */
/* ---------------------------------------------------------------------- */

/**
 * \brief   Confirm that the device answering on the management bus really is
 *          a KSZ8091.
 *
 * \param[in] mdio    MDIO accessors supplied by the MAC layer.
 * \param[in] phyAddr Clause-22 address to probe.
 *
 * \return  ETH_OK when the identity registers match this driver.
 * \retval  ETH_E_PARAM    \p mdio or \p phyAddr is unusable.
 * \retval  ETH_E_HARDWARE The bus read all ones or all zeros, or a device
 *                         answered but is not a KSZ8091.
 * \retval  ETH_E_TIMEOUT  An MDIO transaction did not complete; propagated
 *                         from the MAC layer.
 *
 * \note All three failure modes share ETH_E_HARDWARE because the caller's
 *       only sensible response to any of them is the same - refuse to bring
 *       the interface up. They are separated in the code so that a debugger
 *       breakpoint distinguishes them during bring-up.
 *
 * \note A wrong address also reads back as 0xFFFF, exactly like an absent
 *       PHY. If this fails on a new board, sweep addresses 0..31 once: a hit
 *       at exactly one address means the strap resistors differ from the
 *       schematic, and a hit at every address means MDIO is floating.
 *
 * \note PHYID2's low nibble is the silicon revision and varies between
 *       production batches, so it is masked out by \ref KSZ_PHYID2_MATCHES
 *       before the comparison. Comparing the raw word is the classic way to
 *       build a driver that works on the prototype and fails on the run.
 */
static Eth_ReturnType Ksz8091_Probe(const Eth_PhyMdioType *mdio,
                                    uint8_t phyAddr)
{
    Eth_ReturnType status;
    uint16_t       id1 = 0u;
    uint16_t       id2 = 0u;

    status = Ksz8091_ValidateArgs(mdio, phyAddr);

    if (status == ETH_OK)
    {
        status = mdio->read(phyAddr, KSZ_REG_PHYID1, &id1);
    }

    if (status == ETH_OK)
    {
        status = Ksz8091_CheckBusPattern(id1);
    }

    if (status == ETH_OK)
    {
        status = mdio->read(phyAddr, KSZ_REG_PHYID2, &id2);
    }

    if (status == ETH_OK)
    {
        status = Ksz8091_CheckBusPattern(id2);
    }

    if (status == ETH_OK)
    {
        if (id1 != (uint16_t)KSZ_PHYID1_EXPECTED)
        {
            status = ETH_E_HARDWARE;
        }
        /* MISRA deviation: Dir 4.9 - KSZ_PHYID2_MATCHES is a function-like
         * macro. It is used as supplied because the register header it comes
         * from has been verified against the datasheet and is not edited. */
        else if (!KSZ_PHYID2_MATCHES(id2))
        {
            status = ETH_E_HARDWARE;
        }
        else
        {
            /* Identity confirmed; status stays ETH_OK. */
        }
    }

    return status;
}

/**
 * \brief   Put the PHY into a known state and start auto-negotiation.
 *
 * \param[in] mdio    MDIO accessors supplied by the MAC layer.
 * \param[in] phyAddr Clause-22 address of the PHY.
 *
 * \return  ETH_OK when auto-negotiation has been started.
 * \retval  ETH_E_PARAM    \p mdio or \p phyAddr is unusable.
 * \retval  ETH_E_TIMEOUT  The software reset did not clear in time, or an
 *                         MDIO transaction failed.
 * \retval  ETH_E_HARDWARE A configuration write did not stick when read back.
 *
 * \pre  The PHY has been released from hardware reset by the port layer and
 *       has had its specified recovery time, and \ref Ksz8091_Probe has
 *       confirmed the part.
 * \post Auto-negotiation is running. The function does NOT wait for it to
 *       resolve; poll \ref Ksz8091_GetLinkState for that.
 *
 * \warning Register 0x1F is never written here, and that omission is
 *          deliberate. Bit 7 of that register, RMII Reference Clock Select,
 *          has the opposite meaning on the RND variant fitted to this board
 *          than on the RNA: on an RND, 0 selects the 50 MHz mode and 1
 *          selects 25 MHz. The 50 MHz oscillator on this board therefore
 *          needs the power-on default of 0, which the software reset above
 *          has just restored. Published example code sets this bit while
 *          "configuring the 50 MHz clock" because that is correct on an RNA;
 *          copying it here would tell the PHY to expect 25 MHz and the link
 *          would never pass traffic. Leaving the register alone is the fix.
 *
 * \note The writes are read back. An MDIO path with a mux error or a
 *       marginal pull-up can complete a write with no error indication and
 *       change nothing, and the resulting "auto-negotiation never finishes"
 *       is a much harder symptom to chase than an error returned here.
 */
static Eth_ReturnType Ksz8091_Init(const Eth_PhyMdioType *mdio,
                                   uint8_t phyAddr)
{
    Eth_ReturnType status;
    uint16_t       readback = 0u;

    status = Ksz8091_ValidateArgs(mdio, phyAddr);

    if (status == ETH_OK)
    {
        /* Start from the power-on defaults rather than from whatever a
         * previous run, a warm reset or a bootloader left behind. */
        status = Ksz8091_SoftReset(mdio, phyAddr);
    }

    if (status == ETH_OK)
    {
        Eth_Port_DelayUs(KSZ_RESET_SETTLE_US);

        status = mdio->write(phyAddr, KSZ_REG_ANAR, KSZ_ANAR_ADVERTISE);
    }

    if (status == ETH_OK)
    {
        status = mdio->read(phyAddr, KSZ_REG_ANAR, &readback);
    }

    if (status == ETH_OK)
    {
        /* Only the bits this driver set are checked. Bits it did not write -
         * next page, remote fault - are the PHY's business and may read back
         * with values of their own. */
        if ((readback & KSZ_ANAR_ADVERTISE) != KSZ_ANAR_ADVERTISE)
        {
            status = ETH_E_HARDWARE;
        }
    }

    if (status == ETH_OK)
    {
        /* Enable and restart negotiation in one write. Writing zeros to the
         * rest of BMCR is intentional and not merely convenient: it clears
         * POWER_DOWN, ISOLATE and LOOPBACK. An isolated PHY still answers
         * every MDIO read normally while passing no frame at all, which is
         * one of the most misleading states this device has. The forced
         * SPEED_100 and FULL_DUPLEX bits are left clear because they have no
         * effect while AUTONEG_EN is set. */
        status = mdio->write(phyAddr, KSZ_REG_BMCR,
                             (uint16_t)(KSZ_BMCR_AUTONEG_EN |
                                        KSZ_BMCR_RESTART_AUTONEG));
    }

    if (status == ETH_OK)
    {
        status = mdio->read(phyAddr, KSZ_REG_BMCR, &readback);
    }

    if (status == ETH_OK)
    {
        /* Only AUTONEG_EN is checked. RESTART_AUTONEG is self-clearing and
         * has very likely already cleared by the time this read completes,
         * so testing it would produce a spurious failure. */
        if ((readback & (uint16_t)KSZ_BMCR_AUTONEG_EN) == 0u)
        {
            status = ETH_E_HARDWARE;
        }
    }

    return status;
}

/**
 * \brief   Read the current link state.
 *
 * \param[in]  mdio    MDIO accessors supplied by the MAC layer.
 * \param[in]  phyAddr Clause-22 address of the PHY.
 * \param[out] state   Receives link status, speed and duplex. Always written
 *                     when the arguments are valid, even on failure.
 *
 * \return  ETH_OK when \p state reflects the hardware.
 * \retval  ETH_E_PARAM    \p mdio, \p phyAddr or \p state is unusable.
 * \retval  ETH_E_HARDWARE The management bus read all ones.
 * \retval  ETH_E_TIMEOUT  The MDIO transaction failed; propagated.
 *
 * \post On any return other than ETH_E_PARAM, \p state is fully written -
 *       down and unknown on every failure path. A caller that ignores the
 *       return value therefore still sees a safe value rather than stale
 *       data from a previous poll.
 *
 * \note This performs exactly one MDIO read and never spins, so it is safe
 *       to call from a periodic task.
 *
 * \note BMSR bit 2 is NOT used, although it is the standard link status bit.
 *       On this part it is low-latching: it clears on read and only the
 *       following read shows the present state. Code that reads it once
 *       reports a link that has recovered as still down, and the usual
 *       workaround - read it twice - doubles the bus traffic and still races
 *       a link that changes between the two reads. PHYCTRL1 bit 8 is the
 *       same information without the latch.
 *
 * \note The link is reported up only once the operation mode has also
 *       resolved. Bit 8 can assert a fraction before bits 2:0 name a mode,
 *       and reporting up with ETH_SPEED_UNKNOWN would hand the MAC a speed
 *       it cannot configure. Waiting for both costs one more poll interval
 *       and removes that race entirely.
 */
static Eth_ReturnType Ksz8091_GetLinkState(const Eth_PhyMdioType *mdio,
                                           uint8_t phyAddr,
                                           Eth_LinkStateType *state)
{
    Eth_ReturnType status;
    uint16_t       phyCtrl1 = 0u;
    uint32_t       opMode;

    status = Ksz8091_ValidateArgs(mdio, phyAddr);

    if ((status == ETH_OK) && (state == NULL))
    {
        status = ETH_E_PARAM;
    }

    if (status == ETH_OK)
    {
        /* Establish the safe answer before anything can fail, so that every
         * later exit leaves the caller with "down" rather than with whatever
         * happened to be in the structure. */
        state->up     = false;
        state->speed  = ETH_SPEED_UNKNOWN;
        state->duplex = ETH_DUPLEX_UNKNOWN;

        status = mdio->read(phyAddr, KSZ_REG_PHYCTRL1, &phyCtrl1);
    }

    if (status == ETH_OK)
    {
        /* An idle bus reads 0xFFFF, and bit 8 of 0xFFFF is set - so without
         * this check a disconnected or unpowered PHY reports a link that is
         * permanently up. All zeros needs no check here: it decodes to link
         * down, which is already the truthful answer for a dead bus. */
        if (phyCtrl1 == KSZ_MDIO_ALL_ONES)
        {
            status = ETH_E_HARDWARE;
        }
    }

    if (status == ETH_OK)
    {
        opMode = ((uint32_t)phyCtrl1 & (uint32_t)KSZ_PC1_OPMODE_MASK);

        if (Ksz8091_OpModeResolved(opMode))
        {
            /* MISRA deviation: Dir 4.9 - KSZ_OPMODE_IS_100M and
             * KSZ_OPMODE_IS_FULL_DUPLEX are function-like macros, used as
             * supplied by the verified register header. */
            if (KSZ_OPMODE_IS_100M(opMode))
            {
                state->speed = ETH_SPEED_100_MBPS;
            }
            else
            {
                state->speed = ETH_SPEED_10_MBPS;
            }

            if (KSZ_OPMODE_IS_FULL_DUPLEX(opMode))
            {
                state->duplex = ETH_DUPLEX_FULL;
            }
            else
            {
                state->duplex = ETH_DUPLEX_HALF;
            }

            state->up = ((phyCtrl1 & (uint16_t)KSZ_PC1_LINK_STATUS) != 0u);
        }
        else
        {
            /* Auto-negotiation is still running or the field is reserved.
             * Leave the state as initialised: down and unknown. This is not
             * an error - the caller is expected to poll again. */
        }
    }

    return status;
}

/**
 * \brief Engage or release the KSZ8091 internal loopback.
 *
 * \param[in] mdio    MDIO accessors supplied by the MAC layer.
 * \param[in] phyAddr Clause-22 address of the transceiver.
 * \param[in] enable  true to loop, false to resume normal operation.
 *
 * \retval ETH_OK        The transceiver accepted and reported the new state.
 * \retval ETH_E_PARAM   \p mdio was NULL or \p phyAddr out of range.
 * \retval ETH_E_TIMEOUT An MDIO transfer did not complete.
 * \retval ETH_E_HARDWARE BMCR did not read back as written.
 *
 * \details
 * Loopback is BMCR bit 14. Two things must accompany it, and omitting either
 * produces a test that fails on working hardware:
 *
 * - Auto-negotiation must be DISABLED. With loopback engaged there is no link
 *   partner, so negotiation cannot complete; left enabled it also restarts and
 *   clears the forced speed the loopback path depends on.
 * - Speed and duplex must be FORCED, here to 100 Mbit/s full duplex, because
 *   nothing is going to resolve them. The MAC must then be told the same
 *   values or its transmit path frames incorrectly.
 *
 * On release, auto-negotiation is enabled and restarted rather than merely
 * un-setting the loopback bit: the forced speed would otherwise persist and
 * a subsequent real link could come up at the wrong rate.
 *
 * \note The write is read back. A PHY that silently ignores the loopback bit
 *       would otherwise present as a datapath fault, which is a far more
 *       expensive thing to chase than a rejected register write.
 */
static Eth_ReturnType Ksz8091_SetLoopback(const Eth_PhyMdioType *mdio,
                                          uint8_t phyAddr,
                                          bool enable)
{
    Eth_ReturnType result;
    uint16_t       wanted = 0U;
    uint16_t       readback = 0U;

    result = Ksz8091_ValidateArgs(mdio, phyAddr);

    if (result == ETH_OK)
    {
        if (enable)
        {
            wanted = (uint16_t)(KSZ_BMCR_LOOPBACK |
                                KSZ_BMCR_SPEED_100 |
                                KSZ_BMCR_FULL_DUPLEX);
        }
        else
        {
            wanted = (uint16_t)(KSZ_BMCR_AUTONEG_EN |
                                KSZ_BMCR_RESTART_AUTONEG);
        }

        result = mdio->write(phyAddr, KSZ_REG_BMCR, wanted);
    }

    if (result == ETH_OK)
    {
        /* The transceiver needs a moment to re-time its datapath before the
         * looped route carries traffic reliably. */
        Eth_Port_DelayUs(KSZ_LOOPBACK_SETTLE_US);
        result = mdio->read(phyAddr, KSZ_REG_BMCR, &readback);
    }

    if (result == ETH_OK)
    {
        /* RESTART_AUTONEG is self-clearing, so only compare the bits that
         * are expected to persist. */
        const uint16_t sticky = (uint16_t)~KSZ_BMCR_RESTART_AUTONEG;

        if ((uint16_t)(readback & sticky) != (uint16_t)(wanted & sticky))
        {
            result = ETH_E_HARDWARE;
        }
    }

    return result;
}

/** \} */ /* end of EthPhyKsz8091 */
