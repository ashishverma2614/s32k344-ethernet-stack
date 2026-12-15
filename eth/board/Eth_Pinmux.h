/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/*
 * Eth_Pinmux.h - SIUL2 pad and input-mux configuration for the EMAC
 *
 * Register definitions come from this project's register map,
 * S32K344_Regs.h (IP_SIUL2, SIUL2_MSCR_*_MASK, SIUL2_IMCR_SSS_MASK). Nothing
 * is redefined here.
 *
 * Two different mechanisms are involved, and mixing them up is the single
 * easiest way to get a link that comes up but never passes a frame:
 *
 *   OUTPUTS  the pad's own MSCR.SSS selects which peripheral output drives
 *            it. Field is 3 bits, so legal values are 0..7.
 *
 *   INPUTS   MSCR.SSS plays no part. The pad only needs IBE=1. Selection is
 *            done from the far end, by writing the pad's option number into
 *            the peripheral input's IMCR.SSS (4 bits).
 */

#ifndef ETH_PINMUX_H
#define ETH_PINMUX_H

#include "S32K344_Regs.h"
#include "Eth_Board.h"

/* ------------------------------------------------------------------------
 * IMCR indices
 * ------------------------------------------------------------------------
 * NXP's IOMUX signal sheet numbers these 803..808. Those are NOT register
 * indices - SIUL2_IMCR_COUNT is 379, so IMCR803 does not exist, which is
 * what makes the sheet's numbering look impossible at first read.
 *
 * The sheet uses a FLAT index counted from MSCR0. The SIUL2 layout, as the
 * reference manual gives it and S32K344_Regs.h encodes it, is:
 *
 *     MSCR[220]  array offset 0x240
 *     IMCR[379]  array offset 0xA40
 *
 * and 0xA40 - 0x240 = 0x800 = 512 words. So flat index n maps to IMCR[n-512],
 * with flat 220..511 falling in the reserved hole after the 220-entry MSCR
 * array. Hence 803 -> IMCR[291], and the six EMAC input signals land in the
 * contiguous block IMCR[291..296] - which is how peripheral inputs are
 * grouped, and a good sign the conversion is right.
 *
 * STATUS OF THESE VALUES: the flat numbers come from the IOMUX sheet, and
 * the -512 conversion follows from the layout above, which the SVD agrees
 * with. The signal-to-IMCR assignment is cross-checked in the table at the
 * end of Eth_Board.h.
 *
 * It is cheap to prove on silicon rather than argue about: MDIO's input path
 * runs through IMCR[291], so if reading the PHY identifier returns 0x0022
 * then IMCR[291]/SSS=2 is correct. The Rx entries are proven in turn by the
 * first frame that arrives. Do the MDIO scan before trusting the Rx block.
 */
#define ETH_IMCR_FLAT_TO_INDEX(flat)  ((flat) - 512u)

#define ETH_IMCR_MDIO            ETH_IMCR_FLAT_TO_INDEX(803u)  /* 291 */
#define ETH_IMCR_RX_DV           ETH_IMCR_FLAT_TO_INDEX(804u)  /* 292 */
#define ETH_IMCR_RX_ER           ETH_IMCR_FLAT_TO_INDEX(805u)  /* 293 */
#define ETH_IMCR_RXD0            ETH_IMCR_FLAT_TO_INDEX(806u)  /* 294 */
#define ETH_IMCR_RXD1            ETH_IMCR_FLAT_TO_INDEX(807u)  /* 295 */
#define ETH_IMCR_REFCLK          ETH_IMCR_FLAT_TO_INDEX(808u)  /* 296 */

/* Which pad option each input selects. */
#define ETH_IMCR_SSS_MDIO        2u
#define ETH_IMCR_SSS_RX_DV       2u
#define ETH_IMCR_SSS_RX_ER       1u
#define ETH_IMCR_SSS_RXD0        3u
#define ETH_IMCR_SSS_RXD1        3u
#define ETH_IMCR_SSS_REFCLK      4u

/* Catch an out-of-range index at compile time rather than by scribbling on
 * whatever follows the IMCR array.
 *
 * Guarded because Eth_Cfg.h declares an identical macro, and since Eth_Port.h
 * began including Eth_Cfg.h the two are both in scope here. Defining it only
 * when absent keeps this header usable on its own - it is a board header and
 * has no business requiring the stack's configuration - while letting the
 * stack's own definition win when both are present. The two expansions are
 * the same negative-array-length trick and differ only in the typedef name,
 * so which one wins changes nothing but a symbol in the error message. */
#ifndef ETH_STATIC_ASSERT
#define ETH_STATIC_ASSERT(c, tag) typedef char eth_sa_##tag[(c) ? 1 : -1]
#endif
ETH_STATIC_ASSERT(ETH_IMCR_REFCLK < SIUL2_IMCR_COUNT, imcr_in_range);
ETH_STATIC_ASSERT(ETH_PIN_MDC_SSS  <= 7u,             mdc_sss_fits);
ETH_STATIC_ASSERT(ETH_PIN_MDIO_SSS <= 7u,             mdio_sss_fits);

/* ------------------------------------------------------------------------
 * Pad configuration values
 * ------------------------------------------------------------------------ */
#define ETH_MSCR_SSS(v)   ((uint32_t)(v) & 0x7u)          /* bits 2:0       */
#define ETH_MSCR_OBE      SIUL2_MSCR_OBE_MASK             /* bit 21         */
#define ETH_MSCR_IBE      SIUL2_MSCR_IBE_MASK             /* bit 19         */
#define ETH_MSCR_DSE      SIUL2_MSCR_DSE_MASK             /* bit 8          */
#define ETH_MSCR_SRC      SIUL2_MSCR_SRC_MASK             /* bit 14         */

/* DSE is DELIBERATELY NOT SET, and SRC is set on SOME pads only.
 *
 * DSE (drive strength) is listed for MSCR in the SVD, but is
 * unimplemented on these pads. Measured rather than assumed: writing
 * 0x00284102 to MSCR112 through the debugger, then DSE alone, then SRC alone,
 * the register reads back 0x00280002 every time.
 *
 * That measurement is why SRC must be applied selectively: it is set on
 * exactly four pads, the fast RMII signals MSCR[64] (REF_CLK), [137] (TX_EN),
 * [37] (TXD0) and [36] (TXD1), and on neither MDC nor MDIO.
 *
 * Applying SRC to MDIO as well is not merely redundant, it breaks
 * initialisation: Eth_Port_ConfigurePins verifies the MDIO pad by reading it
 * back and comparing against the value it asked for. A bit that the hardware
 * silently drops turns that check into a false hardware fault, Eth_Init
 * aborts before selecting RMII or releasing the PHY, and every MDIO read then
 * returns zeros - which looks exactly like a dead PHY. That is how this bug
 * presented the first time, and the reason the two macros below are separate.
 */
#define ETH_PAD_OUT(sss)   (ETH_MSCR_SSS(sss) | ETH_MSCR_OBE)
#define ETH_PAD_OUT_FAST(sss) (ETH_PAD_OUT(sss) | ETH_MSCR_SRC)
#define ETH_PAD_BIDIR(sss) (ETH_PAD_OUT(sss) | ETH_MSCR_IBE)
#define ETH_PAD_IN         (ETH_MSCR_IBE)     /* SSS stays 0 - see header  */
#define ETH_PAD_IN_FAST    (ETH_MSCR_IBE | ETH_MSCR_SRC)

/* DSE omitted here too - MSCR149 reads back 0x00200000, i.e. OBE only. */
#define ETH_PAD_GPIO_OUT  (ETH_MSCR_OBE)

/* ------------------------------------------------------------------------
 * Apply the whole mapping
 * ------------------------------------------------------------------------ */
static inline void Eth_Pinmux_Init(void)
{
    SIUL2_Type *const s = IP_SIUL2;

    /* Inputs first.
     *
     * ORDER MATTERS. The PHY latches PHYAD[1:0] and PME_EN off the pins it
     * shares with CRS_DV and RXER at the moment reset is released. If the
     * MCU were driving those pads at that instant the PHY could latch a
     * different address, and every later MDIO access would fail in a way
     * that looks exactly like a dead PHY. Configuring them as inputs here,
     * before PTE21 is taken high, keeps the MCU off them. See the strap
     * discussion in Eth_Phy_Ksz8091.h. */
    s->MSCR[ETH_PIN_RXD0_MSCR]   = ETH_PAD_IN;
    s->MSCR[ETH_PIN_RXD1_MSCR]   = ETH_PAD_IN;
    s->MSCR[ETH_PIN_RX_DV_MSCR]  = ETH_PAD_IN;
    s->MSCR[ETH_PIN_RX_ER_MSCR]  = ETH_PAD_IN;
    s->MSCR[ETH_PIN_REFCLK_MSCR] = ETH_PAD_IN_FAST;

    s->IMCR[ETH_IMCR_RXD0]   = ETH_IMCR_SSS_RXD0;
    s->IMCR[ETH_IMCR_RXD1]   = ETH_IMCR_SSS_RXD1;
    s->IMCR[ETH_IMCR_RX_DV]  = ETH_IMCR_SSS_RX_DV;
    s->IMCR[ETH_IMCR_RX_ER]  = ETH_IMCR_SSS_RX_ER;
    s->IMCR[ETH_IMCR_REFCLK] = ETH_IMCR_SSS_REFCLK;

    /* Outputs. */
    s->MSCR[ETH_PIN_TXD0_MSCR]  = ETH_PAD_OUT_FAST(ETH_PIN_TXD0_SSS);
    s->MSCR[ETH_PIN_TXD1_MSCR]  = ETH_PAD_OUT_FAST(ETH_PIN_TXD1_SSS);
    s->MSCR[ETH_PIN_TX_EN_MSCR] = ETH_PAD_OUT_FAST(ETH_PIN_TX_EN_SSS);
    s->MSCR[ETH_PIN_MDC_MSCR]   = ETH_PAD_OUT(ETH_PIN_MDC_SSS);

    /* MDIO is driven by both ends, so it needs the output mux AND the input
     * buffer, plus its IMCR for the read path. */
    s->MSCR[ETH_PIN_MDIO_MSCR] = ETH_PAD_BIDIR(ETH_PIN_MDIO_SSS);
    s->IMCR[ETH_IMCR_MDIO]     = ETH_IMCR_SSS_MDIO;

    /* PHY reset line as plain GPIO. Left LOW here - the PHY stays in reset
     * until the driver deliberately releases it, so that the pad setup above
     * is already settled before the straps latch. */
    s->MSCR[ETH_PIN_PHY_RESET_MSCR] = ETH_PAD_GPIO_OUT;
}

#endif /* ETH_PINMUX_H */
