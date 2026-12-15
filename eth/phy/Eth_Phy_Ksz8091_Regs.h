/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Phy_Ksz8091_Regs.h
 * \brief   Register map of the Microchip KSZ8091RNA/RND 10/100 Ethernet PHY.
 *
 * \details
 * This header exists so that the numbers which are expensive to get right -
 * register addresses, bit positions, identity values and the handful of
 * behaviours that are counter-intuitive on this particular part - live in one
 * place that has been checked against the datasheet, separately from the
 * driver logic that uses them.
 *
 * Nothing here depends on the S32K344 or on the FRDM-A-S32K344 board. Which
 * address the PHY answers on, how its reset line is wired and what its
 * configuration straps were set to are board facts and live in Eth_Board.h.
 * That separation is what allows the same register header to be reused if the
 * part is ever fitted to a different design.
 *
 * \par Provenance
 * Microchip KSZ8091RNA/RND datasheet DS00002298A, section 4 "Register
 * Descriptions" (Tables 4-3 IEEE-defined, 4-4 vendor). The contents were
 * verified against that document before this file was created and no numeric
 * value in it has been altered since.
 *
 * \par Relationship to the verified original
 * This file is the verified content of src/Eth_Phy_Ksz8091.h. Every constant,
 * comment and warning is carried over unchanged. Exactly three things were
 * added or moved, none of which touches a value:
 *  - the include guard was renamed to match the new file name, so that a
 *    stale copy of the original on the include path cannot silently suppress
 *    this one through a shared guard macro;
 *  - \c stdint.h is included, because \ref KSZ_PHYID2_MATCHES uses
 *    \c uint16_t and a header must not rely on its includer for that;
 *  - Doxygen markup was added, which meant attaching two free-standing
 *    warning paragraphs to the symbols they warn about instead of leaving
 *    them floating between definitions. The wording is untouched.
 *
 * \note MISRA C:2012 Dir 4.9 - this header defines function-like macros
 *       (\ref KSZ_PHYID2_MATCHES, \ref KSZ_OPMODE_IS_100M,
 *       \ref KSZ_OPMODE_IS_FULL_DUPLEX). They are retained in that form
 *       deliberately: rewriting them as inline functions would mean editing a
 *       file whose content has been checked line by line against the
 *       datasheet, and the risk of that edit outweighs the benefit. Each is
 *       written with every parameter fully parenthesised so that it behaves
 *       as an expression in any context.
 */
#ifndef ETH_PHY_KSZ8091_REGS_H
#define ETH_PHY_KSZ8091_REGS_H

#include <stdint.h>

/**
 * \defgroup EthPhyKsz8091Regs KSZ8091 register definitions
 * \brief    Clause-22 and vendor register map of the KSZ8091RNA/RND PHY.
 *
 * \details  Addresses, bit masks and identity constants only. There is no
 *           code in this group and it has no dependency on any MCU.
 * \{
 */

/* ------------------------------------------------------------------------
 * Register addresses
 * ------------------------------------------------------------------------ */

/**
 * \name Register addresses
 * \brief Clause-22 register numbers passed as the \c reg argument of an MDIO
 *        access. 0x00..0x06 are IEEE-defined; 0x1E and 0x1F are vendor
 *        registers specific to this PHY family.
 * \{
 */
#define KSZ_REG_BMCR                 0x00u  /**< Basic Control                */
#define KSZ_REG_BMSR                 0x01u  /**< Basic Status                 */
#define KSZ_REG_PHYID1               0x02u  /**< PHY Identifier 1             */
#define KSZ_REG_PHYID2               0x03u  /**< PHY Identifier 2             */
#define KSZ_REG_ANAR                 0x04u  /**< Auto-Neg Advertisement       */
#define KSZ_REG_ANLPAR               0x05u  /**< Auto-Neg Link Partner Ability*/
#define KSZ_REG_ANER                 0x06u  /**< Auto-Neg Expansion           */
#define KSZ_REG_PHYCTRL1             0x1Eu  /**< PHY Control 1  (vendor)      */
#define KSZ_REG_PHYCTRL2             0x1Fu  /**< PHY Control 2  (vendor)      */
/** \} */

/* ------------------------------------------------------------------------
 * Identity - use this to prove the MDIO path works
 * ------------------------------------------------------------------------ */

/**
 * \name Identity - use this to prove the MDIO path works
 *
 * \details
 * Kendin/Micrel OUI is 0x0010A1.
 * \verbatim
 *   Reg 2h [15:0]  = OUI bits 3..18            -> 0x0022
 *   Reg 3h [15:10] = OUI bits 19..24           -> 0b000101
 *   Reg 3h [9:4]   = model number              -> 0b010110
 *   Reg 3h [3:0]   = silicon revision          -> VARIES BY DIE
 * \endverbatim
 * so PHYID2 reads 0x156r, where r is the revision nibble.
 *
 * \warning The revision nibble MUST be masked before comparing. Testing
 *          PHYID2 against a bare 0x1560 works on one silicon revision and
 *          then mysteriously fails on the next batch of boards.
 *
 * \note A read of 0xFFFF on every register means MDC/MDIO are not reaching
 *       the PHY (wrong pad mux, PHY held in reset, or no MDIO pull-up). A
 *       read of 0x0000 on every register usually means MDIO is shorted low.
 *       Neither is an "address wrong" symptom - a wrong address reads 0xFFFF
 *       too, which is why a 0..31 scan is worth doing once at bring-up.
 * \{
 */

/** Value PHYID1 must return: OUI bits 3..18 of the Kendin/Micrel OUI. */
#define KSZ_PHYID1_EXPECTED          0x0022u

/** Value PHYID2 must return once the revision nibble has been masked off. */
#define KSZ_PHYID2_EXPECTED          0x1560u

/** Mask of the silicon revision nibble in PHYID2, which varies by die. */
#define KSZ_PHYID2_REV_MASK          0x000Fu

/**
 * \brief  Test a PHYID2 reading against the expected value, revision-safe.
 * \param  v Raw 16-bit value read from \ref KSZ_REG_PHYID2.
 * \return Non-zero when the OUI and model number match this part.
 */
#define KSZ_PHYID2_MATCHES(v)        (((v) & (uint16_t)~KSZ_PHYID2_REV_MASK) \
                                       == KSZ_PHYID2_EXPECTED)
/** \} */

/* ------------------------------------------------------------------------
 * 0x00 - Basic Control (BMCR), IEEE 802.3 clause 22
 * ------------------------------------------------------------------------ */

/**
 * \name 0x00 - Basic Control (BMCR), IEEE 802.3 clause 22
 * \brief Bits of the standard control register.
 * \{
 */

/**
 * Software reset. Writing 1 restores every register to its power-on default;
 * the bit then clears itself when the reset completes. Poll it rather than
 * assuming a fixed delay - IEEE 802.3 clause 22.2.4.1.1 allows up to 0.5 s.
 */
#define KSZ_BMCR_RESET               (1u << 15) /**< self-clearing           */

/** Internal digital loopback: transmit data is returned to the receiver. */
#define KSZ_BMCR_LOOPBACK            (1u << 14)

/** Forced speed select when auto-negotiation is disabled: 1 = 100 Mbit/s. */
#define KSZ_BMCR_SPEED_100           (1u << 13) /**< latched from ANEN_SPEED */

/** Enable auto-negotiation. Overrides the forced speed and duplex bits. */
#define KSZ_BMCR_AUTONEG_EN          (1u << 12)

/** Power down the transceiver. MDIO keeps working; no data passes. */
#define KSZ_BMCR_POWER_DOWN          (1u << 11)

/** Electrically isolate the PHY from the MII/RMII bus, MDIO excepted. */
#define KSZ_BMCR_ISOLATE             (1u << 10)

/** Restart auto-negotiation from the beginning. Self-clearing. */
#define KSZ_BMCR_RESTART_AUTONEG     (1u <<  9)

/** Forced duplex select when auto-negotiation is disabled: 1 = full. */
#define KSZ_BMCR_FULL_DUPLEX         (1u <<  8)
/** \} */

/* ------------------------------------------------------------------------
 * 0x01 - Basic Status (BMSR)
 * ------------------------------------------------------------------------ */

/**
 * \name 0x01 - Basic Status (BMSR)
 *
 * \details
 * NOTE the latching behaviour of bit 2: Link Status is LOW-LATCHING. It
 * clears on read and only then reflects the current state. A single read
 * after a link drop reports the drop; you need a second read to see that the
 * link has come back. Read it twice when you mean "is the link up now".
 *
 * \note Because of that, this driver reads \ref KSZ_PC1_LINK_STATUS in
 *       \ref KSZ_REG_PHYCTRL1 instead, which is not latched.
 * \{
 */
#define KSZ_BMSR_AUTONEG_COMPLETE    (1u <<  5) /**< Auto-negotiation done   */
#define KSZ_BMSR_REMOTE_FAULT        (1u <<  4) /**< Partner signalled fault */
#define KSZ_BMSR_AUTONEG_ABLE        (1u <<  3) /**< Part can auto-negotiate */
#define KSZ_BMSR_LINK_UP             (1u <<  2)  /**< low-latching, see above */
#define KSZ_BMSR_JABBER_DETECT       (1u <<  1) /**< Jabber condition seen   */
#define KSZ_BMSR_EXTENDED_CAP        (1u <<  0) /**< Extended registers exist*/
/** \} */

/* ------------------------------------------------------------------------
 * 0x1E - PHY Control 1  (read-mostly status)
 * ------------------------------------------------------------------------ */

/**
 * \name 0x1E - PHY Control 1 (read-mostly status)
 *
 * \details
 * This is the register to use after auto-negotiation. Operation Mode
 * Indication gives resolved speed and duplex directly, which is simpler and
 * less error-prone than intersecting ANAR with ANLPAR by hand.
 * \{
 */
#define KSZ_PC1_PAUSE_ENABLED        (1u <<  9) /**< Flow control resolved   */
#define KSZ_PC1_LINK_STATUS          (1u <<  8) /**< not latching, unlike BMSR */
#define KSZ_PC1_POLARITY_REVERSED    (1u <<  7) /**< Receive pair inverted   */
#define KSZ_PC1_MDIX_STATE           (1u <<  5) /**< 1 = MDI-X, 0 = MDI      */
#define KSZ_PC1_ENERGY_DETECT        (1u <<  4) /**< Signal present on line  */
#define KSZ_PC1_PHY_ISOLATE          (1u <<  3) /**< PHY isolated from MII   */

/** Mask of the Operation Mode Indication field, bits 2:0. */
#define KSZ_PC1_OPMODE_MASK          (7u <<  0)

/** Operation mode 0: auto-negotiation has not resolved yet. */
#define KSZ_PC1_OPMODE_AUTONEG_BUSY  0u  /**< still negotiating              */

/** Operation mode 1: 10BASE-T half duplex. */
#define KSZ_PC1_OPMODE_10_HALF       1u

/** Operation mode 2: 100BASE-TX half duplex. */
#define KSZ_PC1_OPMODE_100_HALF      2u

/** Operation mode 5: 10BASE-T full duplex. */
#define KSZ_PC1_OPMODE_10_FULL       5u

/** Operation mode 6: 100BASE-TX full duplex. */
#define KSZ_PC1_OPMODE_100_FULL      6u

/* 3, 4 and 7 are reserved - treat as "not resolved yet", not as an error */

/**
 * \brief  True when a resolved operation mode is a 100 Mbit/s mode.
 * \param  m Operation Mode Indication field, already masked with
 *           \ref KSZ_PC1_OPMODE_MASK.
 * \return Non-zero for 100BASE-TX half or full duplex.
 */
#define KSZ_OPMODE_IS_100M(m)        (((m) == KSZ_PC1_OPMODE_100_HALF) || \
                                      ((m) == KSZ_PC1_OPMODE_100_FULL))

/**
 * \brief  True when a resolved operation mode is a full-duplex mode.
 * \param  m Operation Mode Indication field, already masked with
 *           \ref KSZ_PC1_OPMODE_MASK.
 * \return Non-zero for 10BASE-T or 100BASE-TX full duplex.
 */
#define KSZ_OPMODE_IS_FULL_DUPLEX(m) (((m) == KSZ_PC1_OPMODE_10_FULL)  || \
                                      ((m) == KSZ_PC1_OPMODE_100_FULL))
/** \} */

/* ------------------------------------------------------------------------
 * 0x1F - PHY Control 2
 * ------------------------------------------------------------------------ */

/**
 * \name 0x1F - PHY Control 2
 * \brief Vendor control register. Its reset default is correct for this
 *        board; see the warning on \ref KSZ_PC2_RMII_REFCLK_SELECT before
 *        writing anything here.
 * \{
 */
#define KSZ_PC2_HP_MDIX              (1u << 15) /**< HP Auto MDI/MDI-X mode  */
#define KSZ_PC2_MDIX_SELECT          (1u << 14) /**< Manual MDI/MDI-X choice */
#define KSZ_PC2_PAIR_SWAP_DISABLE    (1u << 13) /**< Disable pair swap       */
#define KSZ_PC2_FORCE_LINK           (1u << 11) /**< Force link up, test only*/
#define KSZ_PC2_POWER_SAVING         (1u << 10) /**< Enable power saving     */
#define KSZ_PC2_INTERRUPT_LEVEL      (1u <<  9) /**< INTRP active high/low   */
#define KSZ_PC2_ENABLE_JABBER        (1u <<  8) /**< Enable jabber counter   */

/**
 * \brief RMII Reference Clock Select. LEAVE THIS BIT ALONE ON THIS BOARD.
 *
 * \warning
 * !! DO NOT SET KSZ_PC2_RMII_REFCLK_SELECT ON THIS BOARD !!
 *
 * The meaning of bit 7 is INVERTED between the two part variants:
 * \verbatim
 *              bit 7 = 0            bit 7 = 1
 *   KSZ8091RNA  XI = 25 MHz          XI = 50 MHz
 *   KSZ8091RND  XI = 50 MHz          XI = 25 MHz
 * \endverbatim
 * The fitted part is the RND (see Eth_Board.h) driven by a 50 MHz
 * oscillator, so the power-on default of 0 is ALREADY the correct
 * "RMII 50 MHz clock mode". Setting this bit - the intuitive move when you
 * are trying to "configure the 50 MHz clock" - tells the PHY to expect
 * 25 MHz instead and breaks the link.
 *
 * The RNA-oriented example code found in most places does set this bit,
 * because on an RNA that is what selects 50 MHz. Do not copy it.
 */
#define KSZ_PC2_RMII_REFCLK_SELECT   (1u <<  7)

/** Mask of the LED mode field, bits 5:4. */
#define KSZ_PC2_LED_MODE_MASK        (3u <<  4)
/** \} */

/** \} */ /* end of EthPhyKsz8091Regs */

/**
 * \addtogroup EthPhyKsz8091Regs
 * \{
 *
 * \par Strap latching - a constraint on MCU pad configuration
 * PHYAD[1:0], PME_EN and ANEN_SPEED are latched at the DE-ASSERTION of
 * reset, off pins that are shared with the RMII receive signals
 * (CRS_DV/PHYAD1/PHYAD0 on PHY pin 15, RXER/PME_EN on pin 17) and with LED0
 * (ANEN_SPEED on pin 23).
 *
 * The datasheet explicitly warns that a MAC driving those receive pins
 * during power-up or reset can corrupt the latched values.
 *
 * Consequence for the S32K344 side: the pads carrying RX_DV (PTC15) and
 * RX_ER (PTC16) must NOT be configured as outputs while the PHY is in
 * reset. If they are, the PHY can latch a different address and every
 * subsequent MDIO access to address 0 fails - which looks exactly like a
 * dead PHY. Configure those pads as inputs before releasing PTE21.
 *
 * \note A software reset through \ref KSZ_BMCR_RESET does not re-run this
 *       latching, because the straps are sampled on the de-assertion of the
 *       hardware reset pin. The PHY therefore keeps answering on the same
 *       MDIO address across a software reset.
 * \}
 */

#endif /* ETH_PHY_KSZ8091_REGS_H */
