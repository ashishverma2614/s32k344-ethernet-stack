/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file S32K344_Regs.h
 * \brief The S32K344 registers this project touches, and nothing else.
 *
 * \details
 * A deliberately small register map, written for this project from the
 * S32K3xx reference manual. It covers exactly the peripherals the stack and
 * the application program directly:
 *
 * | Block   | Why                                                        |
 * |---------|------------------------------------------------------------|
 * | SIUL2   | pin multiplexing (MSCR, IMCR) and the PHY reset output     |
 * | MC_CGM  | the clock mux that feeds the core, read to derive its rate |
 * | MC_ME   | partition 2 clock gate in front of the EMAC                |
 * | DCM_GPR | the RMII/MII select bit for the EMAC                       |
 * | SWT_0   | the software watchdog, disabled at start-up                |
 * | EMAC    | base address only; the driver defines its own offsets      |
 *
 * Each peripheral is described as a struct whose members sit at the offsets
 * the reference manual gives. The gaps between the registers that are used
 * are plain reserved byte arrays, so a member's position can be checked by
 * reading one number, and the compile-time assertions at the bottom of this
 * file fail the build if any offset is ever edited by mistake.
 *
 * Register and field names follow the reference manual, so a line of code
 * can be looked up there directly. Read-only registers are const.
 *
 * To program a register that is not listed here, add it with its manual
 * offset and an assertion, rather than writing a raw address in the code.
 */

#ifndef S32K344_REGS_H
#define S32K344_REGS_H

#include <stddef.h>
#include <stdint.h>

/* ====================================================================== */
/* SIUL2 - System Integration Unit Lite 2: pads and GPIO                  */
/* ====================================================================== */

/** \brief Base address of SIUL2. */
#define IP_SIUL2_BASE                (0x40290000u)

/** \brief Number of MSCR (pad configuration) registers. */
#define SIUL2_MSCR_COUNT             (220u)

/** \brief Number of IMCR (input routing) registers. */
#define SIUL2_IMCR_COUNT             (379u)

/** \brief SIUL2 registers used here. */
typedef struct
{
    uint8_t           RESERVED_0[0x240];
    /** Pad configuration: output buffer, input buffer, drive, slew, mux. 0x240 */
    volatile uint32_t MSCR[SIUL2_MSCR_COUNT];
    uint8_t           RESERVED_1[0xA40 - 0x5B0];
    /** Input routing: which pad feeds each peripheral input. 0xA40 */
    volatile uint32_t IMCR[SIUL2_IMCR_COUNT];
    uint8_t           RESERVED_2[0x1396 - 0x102C];
    /** Byte-wide output data of pad 149 (PTE21, the PHY reset). 0x1396 */
    volatile uint8_t  GPDO149;
} SIUL2_Type;

/** \brief SIUL2 as a register block. */
#define IP_SIUL2                     ((SIUL2_Type *)IP_SIUL2_BASE)

/** \brief MSCR.OBE, output buffer enable (bit 21). */
#define SIUL2_MSCR_OBE_MASK          (0x00200000u)
/** \brief MSCR.IBE, input buffer enable (bit 19). */
#define SIUL2_MSCR_IBE_MASK          (0x00080000u)
/** \brief MSCR.SRC, slew rate control (bit 14). */
#define SIUL2_MSCR_SRC_MASK          (0x00004000u)
/** \brief MSCR.DSE, drive strength enable (bit 8). */
#define SIUL2_MSCR_DSE_MASK          (0x00000100u)
/** \brief IMCR.SSS, source signal select (bits 3:0). */
#define SIUL2_IMCR_SSS_MASK          (0x0000000Fu)

/* ====================================================================== */
/* MC_CGM - Clock Generation Module                                       */
/* ====================================================================== */

/** \brief Base address of MC_CGM. */
#define IP_MC_CGM_BASE               (0x402D8000u)

/** \brief MC_CGM registers used here: clock mux 0, the core clock. */
typedef struct
{
    uint8_t                 RESERVED_0[0x304];
    /** Mux 0 select status: SELSTAT and the switch-in-progress flag. 0x304 */
    const volatile uint32_t MUX_0_CSS;
    /** Mux 0 divider 0 control (core clock divider). 0x308 */
    volatile uint32_t       MUX_0_DC_0;
    /** Mux 0 divider 1 control (AIPS_PLAT clock divider). 0x30C */
    volatile uint32_t       MUX_0_DC_1;
    uint8_t                 RESERVED_1[0x33C - 0x310];
    /** Mux 0 divider update status. 0x33C */
    const volatile uint32_t MUX_0_DIV_UPD_STAT;
} MC_CGM_Type;

/** \brief MC_CGM as a register block. */
#define IP_MC_CGM                    ((MC_CGM_Type *)IP_MC_CGM_BASE)

/** \brief MUX_0_CSS.SELSTAT, the source currently selected (bits 27:24). */
#define MC_CGM_MUX_0_CSS_SELSTAT_MASK          (0x0F000000u)
/** \brief Shift of MUX_0_CSS.SELSTAT. */
#define MC_CGM_MUX_0_CSS_SELSTAT_SHIFT         (24u)
/** \brief MUX_0_CSS.SWIP, a clock switch is in progress (bit 16). */
#define MC_CGM_MUX_0_CSS_SWIP_MASK             (0x00010000u)
/** \brief MUX_0_DC_0.DE, divider enable (bit 31). */
#define MC_CGM_MUX_0_DC_0_DE_MASK              (0x80000000u)
/** \brief MUX_0_DC_0.DIV, divide value minus one (bits 18:16). */
#define MC_CGM_MUX_0_DC_0_DIV_MASK             (0x00070000u)
/** \brief Shift of MUX_0_DC_0.DIV. */
#define MC_CGM_MUX_0_DC_0_DIV_SHIFT            (16u)
/** \brief MUX_0_DC_1.DE, divider enable (bit 31). */
#define MC_CGM_MUX_0_DC_1_DE_MASK              (0x80000000u)
/** \brief MUX_0_DC_1.DIV, divide value minus one (bits 18:16). */
#define MC_CGM_MUX_0_DC_1_DIV_MASK             (0x00070000u)
/** \brief Shift of MUX_0_DC_1.DIV. */
#define MC_CGM_MUX_0_DC_1_DIV_SHIFT            (16u)
/** \brief MUX_0_DIV_UPD_STAT.DIV_STAT, a divider update is pending (bit 0). */
#define MC_CGM_MUX_0_DIV_UPD_STAT_DIV_STAT_MASK (0x00000001u)

/* ====================================================================== */
/* MC_ME - Mode Entry Module                                              */
/* ====================================================================== */

/** \brief Base address of MC_ME. */
#define IP_MC_ME_BASE                (0x402DC000u)

/** \brief MC_ME registers used here: the key and partition 2. */
typedef struct
{
    /** Control key: writing the two key words commits a partition update. 0x000 */
    volatile uint32_t       CTL_KEY;
    uint8_t                 RESERVED_0[0x500 - 0x004];
    /** Partition 2 process configuration. 0x500 */
    volatile uint32_t       PRTN2_PCONF;
    /** Partition 2 process update request. 0x504 */
    volatile uint32_t       PRTN2_PUPD;
    /** Partition 2 status. 0x508 */
    const volatile uint32_t PRTN2_STAT;
    uint8_t                 RESERVED_1[0x514 - 0x50C];
    /** Partition 2 clock status, peripheral set 1 (bit 0 = EMAC). 0x514 */
    const volatile uint32_t PRTN2_COFB1_STAT;
    uint8_t                 RESERVED_2[0x534 - 0x518];
    /** Partition 2 clock enable, peripheral set 1 (bit 0 = EMAC). 0x534 */
    volatile uint32_t       PRTN2_COFB1_CLKEN;
} MC_ME_Type;

/** \brief MC_ME as a register block. */
#define IP_MC_ME                     ((MC_ME_Type *)IP_MC_ME_BASE)

/** \brief PRTN2_PCONF.PCE, partition clock enable (bit 0). */
#define MC_ME_PRTN2_PCONF_PCE_MASK            (0x00000001u)
/** \brief PRTN2_PUPD.PCUD, partition clock update (bit 0). */
#define MC_ME_PRTN2_PUPD_PCUD_MASK            (0x00000001u)
/** \brief PRTN2_STAT.PCS, partition clock status (bit 0). */
#define MC_ME_PRTN2_STAT_PCS_MASK             (0x00000001u)
/** \brief PRTN2_COFB1_CLKEN.REQ32, the EMAC's clock request (bit 0). */
#define MC_ME_PRTN2_COFB1_CLKEN_REQ32_MASK    (0x00000001u)

/* ====================================================================== */
/* DCM_GPR - Device Configuration Module general purpose registers        */
/* ====================================================================== */

/** \brief Base address of DCM_GPR. */
#define IP_DCM_GPR_BASE              (0x402AC000u)

/** \brief DCM_GPR registers used here. */
typedef struct
{
    uint8_t           RESERVED_0[0x600];
    /** Read-write GPR kept over functional reset; holds the RMII select. 0x600 */
    volatile uint32_t DCMRWF1;
} DCM_GPR_Type;

/** \brief DCM_GPR as a register block. */
#define IP_DCM_GPR                   ((DCM_GPR_Type *)IP_DCM_GPR_BASE)

/** \brief DCMRWF1.RMII_MII_SEL: 1 selects RMII for the EMAC (bit 7). */
#define DCM_GPR_DCMRWF1_RMII_MII_SEL_MASK     (0x00000080u)

/* ====================================================================== */
/* SWT_0 - Software Watchdog Timer 0                                      */
/* ====================================================================== */

/** \brief Base address of SWT_0. */
#define IP_SWT_0_BASE                (0x40270000u)

/** \brief SWT registers used here. */
typedef struct
{
    /** Control: WEN enables the watchdog. 0x00 */
    volatile uint32_t CR;
    uint8_t           RESERVED_0[0x10 - 0x04];
    /** Service and unlock sequence register. 0x10 */
    volatile uint32_t SR;
} SWT_Type;

/** \brief SWT_0 as a register block. */
#define IP_SWT_0                     ((SWT_Type *)IP_SWT_0_BASE)

/** \brief CR.WEN, watchdog enable (bit 0). */
#define SWT_CR_WEN_MASK              (0x00000001u)

/* ====================================================================== */
/* EMAC - the Ethernet MAC                                                */
/* ====================================================================== */

/**
 * \brief Base address of the EMAC.
 *
 * Only the base is given. The driver in eth/mac_eqos/ defines every
 * register offset it uses itself, so it carries no dependence on this file.
 */
#define IP_EMAC_BASE                 (0x40480000u)

/* ====================================================================== */
/* Layout checks: a wrong offset fails the build, not the board           */
/* ====================================================================== */

/** \cond S32K344_REGS_INTERNAL */
#define S32K344_REGS_CHECK(cond, name) \
    typedef char s32k344_regs_check_##name[(cond) ? 1 : -1]

S32K344_REGS_CHECK(offsetof(SIUL2_Type, MSCR)    == 0x0240u, siul2_mscr);
S32K344_REGS_CHECK(offsetof(SIUL2_Type, IMCR)    == 0x0A40u, siul2_imcr);
S32K344_REGS_CHECK(offsetof(SIUL2_Type, GPDO149) == 0x1396u, siul2_gpdo149);

S32K344_REGS_CHECK(offsetof(MC_CGM_Type, MUX_0_CSS)          == 0x304u, cgm_css);
S32K344_REGS_CHECK(offsetof(MC_CGM_Type, MUX_0_DC_0)         == 0x308u, cgm_dc0);
S32K344_REGS_CHECK(offsetof(MC_CGM_Type, MUX_0_DC_1)         == 0x30Cu, cgm_dc1);
S32K344_REGS_CHECK(offsetof(MC_CGM_Type, MUX_0_DIV_UPD_STAT) == 0x33Cu, cgm_upd);

S32K344_REGS_CHECK(offsetof(MC_ME_Type, CTL_KEY)           == 0x000u, me_key);
S32K344_REGS_CHECK(offsetof(MC_ME_Type, PRTN2_PCONF)       == 0x500u, me_pconf);
S32K344_REGS_CHECK(offsetof(MC_ME_Type, PRTN2_PUPD)        == 0x504u, me_pupd);
S32K344_REGS_CHECK(offsetof(MC_ME_Type, PRTN2_STAT)        == 0x508u, me_stat);
S32K344_REGS_CHECK(offsetof(MC_ME_Type, PRTN2_COFB1_STAT)  == 0x514u, me_cofb1_stat);
S32K344_REGS_CHECK(offsetof(MC_ME_Type, PRTN2_COFB1_CLKEN) == 0x534u, me_cofb1_clken);

S32K344_REGS_CHECK(offsetof(DCM_GPR_Type, DCMRWF1) == 0x600u, dcm_dcmrwf1);

S32K344_REGS_CHECK(offsetof(SWT_Type, CR) == 0x00u, swt_cr);
S32K344_REGS_CHECK(offsetof(SWT_Type, SR) == 0x10u, swt_sr);
/** \endcond */

#endif /* S32K344_REGS_H */
