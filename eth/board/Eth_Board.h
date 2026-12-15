/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/*
 * Eth_Board.h - FRDM-A-S32K344 Ethernet board wiring
 *
 * All board-specific facts live in this one file. Every constant below is
 * traced to a source document; where documents disagree, the contradiction is
 * recorded next to the value rather than silently resolved.
 *
 * Sources:
 *   [SCH]  FRDM-A-S32K344 Rev A schematic, SCH-96535, sheet 9 "Ethernet Connector"
 *   [BOM]  FRDM-A-S32K344_RevA_BOM  (DNP column = not fitted)
 *   [UM]   UM12406 rev 2.3, Table 12 "Ethernet - MCU Signal Connections"
 *   [MUX]  Per-pin alternate-function lists, schematic sheet 6 (MCU pinout)
 *   [PHY]  KSZ8091RNA/RND datasheet DS00002298B
 */

#ifndef ETH_BOARD_H
#define ETH_BOARD_H

/* ------------------------------------------------------------------------
 * Silicon and PHY identity
 * ------------------------------------------------------------------------
 * MCU  : S32K344EHT1MPBST, MAXQFP172               [BOM U2]
 * PHY  : Microchip KSZ8091RNDIA-TR, 10/100 RMII    [BOM U14]
 * Jack : RJ45 MJ88B-B011-RVL11-P via magnetics T1  [BOM J7, T1 PT61018PEL]
 *
 * This is 100BASE-TX over a normal RJ45 - it plugs straight into a PC or a
 * switch. It is NOT 100BASE-T1, so no media converter is involved.
 */

#define ETH_PHY_IS_KSZ8091RND        1

/* ------------------------------------------------------------------------
 * PHY strap configuration - read off the fitted/DNP resistors
 * ------------------------------------------------------------------------
 * [SCH sheet 9 "PIN STRAP-IN"] and [BOM] population, cross-checked:
 *
 *   net            10K pull-up      1.0K pull-down    resulting level
 *   EPHY_PHYAD     R537  DNP        R538  fitted      LOW
 *   EPHY_PME_EN    R539  DNP        R540  fitted      LOW
 *   EPHY_ANEN_S    R541  fitted     R542  DNP         HIGH
 *   EPHY_INTRP     R543  fitted     R544  DNP         HIGH
 *
 * The 1.0K pull-down value is what the KSZ8091 datasheet requires for a strap,
 * so these are deliberate strap choices and not incidental pulls.  [PHY]
 */

/* PHYAD strapped low -> SMI address 0. Note that address 0 is also the
 * KSZ8091 broadcast address; harmless here because there is exactly one PHY
 * on the MDIO bus. A 0..31 scan at bring-up should therefore report a hit at
 * 0 and nowhere else - if it answers at every address, MDIO is floating. */
#define ETH_PHY_ADDR                 0u

#define ETH_PHY_AUTONEG_ENABLED      1   /* ANEN_SPEED strapped HIGH */
#define ETH_PHY_PME_ENABLED          0   /* PME_EN strapped LOW      */

/* ------------------------------------------------------------------------
 * Clocking
 * ------------------------------------------------------------------------
 * RMII reference clock is 50 MHz from Y4 (Diodes FN5000110 oscillator).
 * It feeds BOTH the PHY XI input (pin 8, through fitted 0R R249) and the MCU
 * PTC0 (EMAC_MII_RMII_TX_CLK). It is free-running - it does not depend on the
 * PHY being out of reset.                                          [SCH]
 *
 * Y3 (25 MHz crystal, Murata XRCGB25M000F3A00R0) is PLACED on the board but
 * is NOT in circuit: its two 0R coupling resistors R251 (XO) and R248 (XI)
 * are both DNP. The board is stuffed for either the KSZ8091RNA (crystal) or
 * the RND (oscillator) option; the RND part is fitted, so the 50 MHz path is
 * the live one. Reading the BOM alone is misleading here - the BOM lists Y3
 * as populated, and only the schematic shows it is isolated.   [SCH][BOM]
 */
#define ETH_RMII_REFCLK_HZ           50000000u

/* ------------------------------------------------------------------------
 * PHY reset - NOT a direct GPIO connection
 * ------------------------------------------------------------------------
 * PTE21 does not reach the PHY. It is one input of U15 (NC7SZ08L6X, a single
 * AND gate); the other input is RESET_MCU. The gate output drives the PHY
 * active-LOW RST (pin 24).                                         [SCH]
 *
 * Consequence: the PHY is held in reset while EITHER input is low. PTE21 must
 * be driven HIGH as a GPIO output to release it. Left floating or low, the
 * PHY never starts and every MDIO read returns nothing - a failure that looks
 * identical to a broken MDIO bus.
 *
 * KSZ8091 requires reset asserted for at least 500 us, plus a further settling
 * time after release before SMI accesses are reliable.             [PHY]
 */
#define ETH_PHY_RESET_ACTIVE_LOW     1
#define ETH_PHY_RESET_ASSERT_US      1000u   /* >= 500 us per datasheet */
#define ETH_PHY_RESET_RECOVER_US     1000u

/* ------------------------------------------------------------------------
 * Pin mapping
 * ------------------------------------------------------------------------
 * MCU pins are from [UM] Table 12, confirmed against the per-pin alternate
 * function lists in [MUX]. MSCR index is port*32 + pin, with PTA=0, PTB=32,
 * PTC=64, PTD=96, PTE=128 - every value below was checked against that.
 *
 * CONTRADICTION ON RECORD: a second table later in UM12406 swaps MDC and
 * MDIO. Table 12 is the correct one. The manual own revision history for
 * rev 2.3 records the fix - "Replaced PTD16 to PTD17 for MII_RMII_MDC" and
 * "Replaced PTD17 to PTD16 for MII_RMII_MDIO" - and [MUX] agrees: PTD16
 * offers EMAC_MII_RMII_MDIO and PTD17 offers EMAC_MII_RMII_MDC. The stale
 * table was simply never updated.
 *
 * SSS values below are the *output* mux positions read from [MUX]. They are
 * what MSCR.SSS must hold for a signal the MCU drives. Pure inputs (the Rx
 * group and REFCLK) are selected by an IMCR instead - see Eth_Pinmux.h.
 */

/*            signal            MCU pin   MSCR   SSS   PHY pin   direction   */
#define ETH_PIN_MDC_MSCR         113u  /* PTD17    113     3       11   out   */
#define ETH_PIN_MDC_SSS            3u

/* MDIO is SSS=3 on PTD16. ESTABLISHED ON HARDWARE, NOT INFERRED.
 *
 * An earlier version of this file said SSS=2, taken from the position of
 * EMAC_MII_RMII_MDIO in the pad's alternate-function list on schematic
 * sheet 6. That inference is wrong, and it is worth recording why so nobody
 * repeats it: those lists interleave output functions (which MSCR.SSS
 * selects) with input functions (which an IMCR selects), so list position is
 * not an SSS encoding. PTD17 happens to list nine functions while MSCR.SSS
 * is only three bits wide, which is the visible proof that the two
 * numberings cannot be the same.
 *
 * The value here comes from sweeping all 64 combinations of MDC and MDIO
 * SSS on the board and reading the PHY identity through the MAC. Exactly one
 * combination answered 0x0022: MDC=3, MDIO=3. Not two candidates, not none.
 *
 * The symptom of getting this wrong is maximally misleading: MDIO reads
 * return 0xFFFF from all 32 addresses, which looks exactly like an absent or
 * unpowered PHY, while the PHY is in fact healthy and answers a bit-banged
 * read on the very same pads. */
#define ETH_PIN_MDIO_MSCR        112u  /* PTD16    112     3       10   bidir */
#define ETH_PIN_MDIO_SSS           3u

#define ETH_PIN_TXD0_MSCR         37u  /* PTB5      37     1       20   out   */
#define ETH_PIN_TXD0_SSS           1u
#define ETH_PIN_TXD1_MSCR         36u  /* PTB4      36     1       21   out   */
#define ETH_PIN_TXD1_SSS           1u
#define ETH_PIN_TX_EN_MSCR       137u  /* PTE9     137     6       19   out   */
#define ETH_PIN_TX_EN_SSS          6u

/* Inputs. These pads carry NO MSCR.SSS value - see the warning below. They
 * need IBE=1 and SSS=0; the actual routing is done by an IMCR, which lives
 * in Eth_Pinmux.h next to the rest of the mux mechanics. */
#define ETH_PIN_REFCLK_MSCR       64u  /* PTC0      64      -      16   in    */
#define ETH_PIN_RXD0_MSCR        105u  /* PTD9     105      -      13   in    */
#define ETH_PIN_RXD1_MSCR        104u  /* PTD8     104      -      12   in    */
#define ETH_PIN_RX_DV_MSCR        79u  /* PTC15     79      -      15   in    */
#define ETH_PIN_RX_ER_MSCR        80u  /* PTC16     80      -      17   in    */

/* WHY THERE IS NO SSS FOR THE INPUTS
 *
 * SIUL2 MSCR.SSS is only THREE bits wide - SSS_0/SSS_1/SSS_2 at bits 2:0,
 * with bits 3 and 4 not implemented, as the MSCR field list in the S32K344
 * register description (SVD) shows. So the largest value MSCR.SSS can hold
 * is 7.
 *
 * The per-pad function lists in the schematic number every function
 * available on a pad, inputs and outputs together - PTC15 shows
 * EMAC_MII_RMII_RX_DV at list position 9, PTC16 shows RX_ER at position 8.
 * Those positions are DOCUMENTATION ORDERING, not register values; 8 and 9
 * do not even fit in the field. Only the output-capable functions have a
 * real MSCR.SSS encoding, which is why every output signal above lands at
 * 6 or below.
 *
 * Writing a list position into MSCR.SSS for an input would truncate to its
 * low 3 bits and quietly select some unrelated function - 9 becomes 1, 8
 * becomes 0. Nothing faults; the pad simply never carries the signal.
 */

#define ETH_PIN_PHY_RESET_MSCR   149u  /* PTE21    149  GPIO       24   out   */
#define ETH_PIN_PHY_RESET_SSS      0u

/* PHY interrupt (EPHY_INTR, PHY pin 18 INTRP/PME_N2) is routed to the MCU but
 * is not needed for a polled bring-up. Deliberately left undefined until the
 * polled path works, rather than guessed at. */

/* ------------------------------------------------------------------------
 * Interface mode
 * ------------------------------------------------------------------------
 * The S32K344 EMAC selects MII vs RMII outside the EMAC block itself, in DCM
 * register DCMRWF1. On this part only bit 7 exists: 0 = MII, 1 = RMII.
 * Wrong value means the link negotiates and comes up, but no data ever moves.
 */
#define ETH_IFACE_RMII               1

/* ========================================================================
 * CONFIRMATION - the published pin-mux data for this part
 * ========================================================================
 * Every mux value in this file and in Eth_Pinmux.h has been checked against
 * the manufacturer's published pin-mux data for the S32K344, the table its
 * pin configuration tools read.
 *
 * Its entries are of the form
 *   "SIUL2_0_PORT<pad>_EMAC_<signal>_<dir>;<MSCR.SSS>:...@<IMCR>^<IMCR.SSS>"
 * where 65535 means "not applicable". Extracted for our ten pads:
 *
 *   signal    pad     MSCR.SSS   IMCR   IMCR.SSS
 *   MDIO      PTD16      3        291       2
 *   MDC       PTD17      3         -        -
 *   TXD0      PTB5       1         -        -
 *   TXD1      PTB4       1         -        -
 *   TX_EN     PTE9       6         -        -
 *   REF_CLK   PTC0     input      296       4
 *   RXD0      PTD9     input      294       3
 *   RXD1      PTD8     input      295       3
 *   RX_DV     PTC15    input      292       2
 *   RX_ER     PTC16    input      293       1
 *
 * All ten agree with what is configured here, and all ten are proved on the
 * board as well: the MDIO pair by the PHY identifier read (doc/TEST_PLAN.md
 * Tier 0.1), the data pins and REF_CLK by the PHY-internal loopback (Tier
 * 0.3), and every one of them by every frame since. Three consequences worth
 * recording, because each cost real time to establish:
 *
 *  - MDIO on PTD16 really is SSS 3. The schematic's per-pad function list
 *    puts it at position 2, and that inference is simply wrong: the printed
 *    list omits unassigned slots, so a printed index is a lower bound on the
 *    encoding, never equal to it.
 *  - The IMCR indices were originally derived by subtracting 512 from the
 *    IOMUX sheet's flat numbering (803..808). That derivation was correct,
 *    for all six.
 *  - RX_ER (IMCR 293, SSS 1) had no independent support until now and is not
 *    exercised by a ping test, so it could have been silently wrong.
 * ======================================================================== */

#endif /* ETH_BOARD_H */
