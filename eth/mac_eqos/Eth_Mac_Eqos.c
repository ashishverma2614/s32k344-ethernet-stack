/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/**
 * \file    Eth_Mac_Eqos.c
 * \brief   Synopsys DesignWare DWC_EQOS Ethernet MAC driver.
 *
 * \details
 * Implements \ref Eth_Mac_Eqos.h "Eth_Mac_Eqos.h": reset and configuration of
 * the MAC, MTL and DMA blocks, the normal-format descriptor rings, a polled
 * zero-copy data path and a clause-22 MDIO master.
 *
 * \par Why there is not one SoC-specific line in this file
 * The DWC_EQOS register map is fixed by Synopsys, not by the integrator. What
 * changes between an S32K344, an i.MX RT, an STM32MP1 and an RZ/N is the base
 * address, the clock tree, the pin multiplexer, the MII/RMII selection and
 * the cache architecture - and every one of those is behind \ref Eth_Port.h.
 * This file consequently includes no device header, references no peripheral
 * instance and hard-codes no address. Register offsets below are the
 * architectural offsets of the IP itself and are identical on every device
 * that carries it; they are reached through Eth_Port_GetMacBase().
 *
 * \par The OWN bit, which is the whole design
 * Each descriptor carries an OWN bit in word 3. It is a one-bit mailbox
 * between two independent machines:
 *   - OWN = 1 means the DMA owns the descriptor. Software must not read or
 *     write any part of it, nor touch the buffer it points at.
 *   - OWN = 0 means software owns it. The DMA will not advance past it.
 *
 * Transmit hands ownership *to* the DMA by setting OWN last, after every
 * other word of the descriptor and after the buffer contents have been
 * flushed out of the cache. Receive takes ownership *back* when the DMA
 * clears OWN to say it has written a frame.
 *
 * Two mistakes are common and both produce the same striking symptom - a
 * driver that moves exactly one ring's worth of frames and then stops dead:
 *   -# forgetting to give a receive descriptor back after consuming it, so
 *      the ring runs out of OWN = 1 entries and the engine suspends; and
 *   -# never reclaiming completed transmit descriptors, so every slot stays
 *      marked in use even though the DMA released it long ago.
 * Both are handled here, in Eth_Mac_RxDescArm() and Eth_Mac_ReclaimTx().
 *
 * \par Descriptor stride and the data cache
 * A normal descriptor is four 32-bit words - 16 octets - so two of them share
 * a 32-octet cache line. That is a real hazard: invalidating one descriptor
 * after the DMA has written it would also discard whatever software had
 * written into its neighbour. The DMA_CH0_CONTROL.DSL field exists for
 * exactly this. Setting it to four words makes the hardware skip 16 octets
 * between descriptors, giving each one a private 32-octet line, which makes
 * per-descriptor cache maintenance safe. The padding words below are the
 * memory the hardware is told to skip.
 *
 * \par MISRA C:2012
 * Deviations are marked in place with a comment beginning "MISRA deviation:".
 * The recurring ones are Rule 11.4 (integer to pointer conversion, which is
 * unavoidable for memory-mapped registers and for descriptor buffer
 * addresses) and Rule 1.2 (the \c __attribute__ and inline assembly language
 * extensions, needed for DMA alignment and for memory barriers).
 */

#include "Eth_Mac_Eqos.h"
#include "Eth_Port.h"
#include "Eth_Cfg.h"

/**
 * \addtogroup eth_mac_eqos
 * \{
 */

/* ====================================================================== */
/* Compiler support                                                       */
/* ====================================================================== */

/**
 * \brief Full memory barrier, ordering both the compiler and the core.
 *
 * \details
 * Needed at three places: before an OWN bit is set, so the rest of the
 * descriptor is in memory first; after it is set, so the tail pointer write
 * cannot be reordered ahead of it; and around cache maintenance. Without it
 * the compiler is free to sink the descriptor stores past the OWN store and
 * the core is free to let them complete out of order, and the DMA will
 * cheerfully act on a half-written descriptor.
 *
 * MISRA deviation: Rule 1.2 (language extension). There is no way to express
 * a data synchronisation barrier in standard C, and no correct DMA driver can
 * be written without one.
 */
#if defined(__GNUC__)
#if defined(__ARM_ARCH)
#define ETH_MAC_BARRIER()   __asm volatile ("dsb 0xF" ::: "memory")
#else
#define ETH_MAC_BARRIER()   __asm volatile ("" ::: "memory")
#endif
#else
#define ETH_MAC_BARRIER()   ((void)0)
#endif

/**
 * \brief Alignment attribute applied to descriptor rings and DMA buffers.
 *
 * \details
 * The IP requires descriptors to be 32-bit aligned; 32-octet alignment is
 * chosen instead so that a descriptor or buffer never shares a cache line
 * with anything else. A clean or invalidate then cannot damage a neighbour.
 *
 * MISRA deviation: Rule 1.2 (language extension). Alignment stronger than the
 * natural alignment of the type cannot be requested in C99.
 */
#if defined(__GNUC__)
#define ETH_MAC_DMA_ALIGN   __attribute__((aligned(32)))
#else
#define ETH_MAC_DMA_ALIGN
#endif

/* ====================================================================== */
/* DWC_EQOS register offsets                                              */
/* ====================================================================== */

/** \name Register offsets from the MAC base address
 *  Architectural offsets of the DWC_EQOS. Identical on every integration.
 *  \{ */
#define ETH_EQOS_REG_MAC_CONFIGURATION      (0x0000U) /**< Core mode bits.   */
#define ETH_EQOS_REG_MAC_PACKET_FILTER      (0x0008U) /**< Address filter.   */
#define ETH_EQOS_REG_MAC_Q0_TX_FLOW_CTRL    (0x0070U) /**< Pause generation. */
#define ETH_EQOS_REG_MAC_RX_FLOW_CTRL       (0x0090U) /**< Pause reaction.   */
#define ETH_EQOS_REG_MAC_RXQ_CTRL0          (0x00A0U) /**< RxQ enable.       */
#define ETH_EQOS_REG_MAC_INTERRUPT_ENABLE   (0x00B4U) /**< MAC interrupts.   */
#define ETH_EQOS_REG_MAC_VERSION            (0x0110U) /**< IP version.       */
#define ETH_EQOS_REG_MAC_DEBUG              (0x0114U) /**< Engine idle bits. */
#define ETH_EQOS_REG_MAC_HW_FEATURE1        (0x0120U) /**< FIFO sizes.       */
#define ETH_EQOS_REG_MAC_MDIO_ADDRESS       (0x0200U) /**< MDIO command.     */
#define ETH_EQOS_REG_MAC_MDIO_DATA          (0x0204U) /**< MDIO data.        */
#define ETH_EQOS_REG_MAC_ADDRESS0_HIGH      (0x0300U) /**< Station addr hi.  */
#define ETH_EQOS_REG_MAC_ADDRESS0_LOW       (0x0304U) /**< Station addr lo.  */
#define ETH_EQOS_REG_MTL_OPERATION_MODE     (0x0C00U) /**< MTL scheduling.   */
#define ETH_EQOS_REG_MTL_RXQ_DMA_MAP0       (0x0C30U) /**< RxQ to channel.   */
#define ETH_EQOS_REG_MTL_TXQ0_OP_MODE       (0x0D00U) /**< Tx queue mode.    */
#define ETH_EQOS_REG_MTL_RXQ0_OP_MODE       (0x0D30U) /**< Rx queue mode.    */
#define ETH_EQOS_REG_DMA_MODE               (0x1000U) /**< DMA reset/arb.    */
#define ETH_EQOS_REG_DMA_SYSBUS_MODE        (0x1004U) /**< Bus burst mode.   */
#define ETH_EQOS_REG_DMA_CH0_CONTROL        (0x1100U) /**< Skip length.      */
#define ETH_EQOS_REG_DMA_CH0_TX_CONTROL     (0x1104U) /**< Tx start/PBL.     */
#define ETH_EQOS_REG_DMA_CH0_RX_CONTROL     (0x1108U) /**< Rx start/RBSZ.    */
#define ETH_EQOS_REG_DMA_CH0_TXDESC_LIST    (0x1114U) /**< Tx ring base.     */
#define ETH_EQOS_REG_DMA_CH0_RXDESC_LIST    (0x111CU) /**< Rx ring base.     */
#define ETH_EQOS_REG_DMA_CH0_TXDESC_TAIL    (0x1120U) /**< Tx tail pointer.  */
#define ETH_EQOS_REG_DMA_CH0_RXDESC_TAIL    (0x1128U) /**< Rx tail pointer.  */
#define ETH_EQOS_REG_DMA_CH0_TXDESC_RLEN    (0x112CU) /**< Tx ring length.   */
#define ETH_EQOS_REG_DMA_CH0_RXDESC_RLEN    (0x1130U) /**< Rx ring length.   */
#define ETH_EQOS_REG_DMA_CH0_INT_ENABLE     (0x1134U) /**< Channel ints.     */
#define ETH_EQOS_REG_DMA_CH0_STATUS         (0x1160U) /**< Channel status.   */
/** \} */

/* ====================================================================== */
/* DWC_EQOS register fields                                               */
/* ====================================================================== */

/** \name MAC_CONFIGURATION
 *  \{ */
#define ETH_EQOS_MAC_CONF_RE            (0x00000001UL) /**< Receiver enable. */
#define ETH_EQOS_MAC_CONF_TE            (0x00000002UL) /**< Transmit enable. */
#define ETH_EQOS_MAC_CONF_DCRS          (0x00000200UL) /**< Ignore CRS.      */
#define ETH_EQOS_MAC_CONF_LM            (0x00001000UL) /**< Loopback mode.   */
#define ETH_EQOS_MAC_CONF_DM            (0x00002000UL) /**< 1 = full duplex. */
#define ETH_EQOS_MAC_CONF_FES           (0x00004000UL) /**< 1 = 100 Mbit/s.  */
#define ETH_EQOS_MAC_CONF_PS            (0x00008000UL) /**< 1 = MII/RMII.    */
#define ETH_EQOS_MAC_CONF_ACS           (0x00100000UL) /**< Auto pad strip.  */
#define ETH_EQOS_MAC_CONF_CST           (0x00200000UL) /**< CRC strip.       */
#define ETH_EQOS_MAC_CONF_IPC           (0x08000000UL) /**< Rx csum offload. */
/** \} */

/** \name MAC_PACKET_FILTER
 *  \{ */
#define ETH_EQOS_MAC_FILTER_PR          (0x00000001UL) /**< Promiscuous.     */
#define ETH_EQOS_MAC_FILTER_RA          (0x80000000UL) /**< Receive all.     */
/** \} */

/** \name MAC_RXQ_CTRL0
 *  \{ */
#define ETH_EQOS_MAC_RXQ_CTRL0_Q0EN_SHIFT   (0U)          /**< Field shift.  */
#define ETH_EQOS_MAC_RXQ_CTRL0_Q0EN_MASK    (0x00000003UL)/**< Field mask.   */
/** Queue 0 enabled for generic (DCB) traffic. 00 = disabled, 01 = AV. */
#define ETH_EQOS_MAC_RXQ_ENABLE_DCB         (2UL)
/** \} */

/** \name MAC_DEBUG - engine activity, used to confirm a clean stop
 *  \{ */
#define ETH_EQOS_MAC_DEBUG_RPESTS       (0x00000001UL) /**< Rx path active.  */
#define ETH_EQOS_MAC_DEBUG_TPESTS       (0x00010000UL) /**< Tx path active.  */
/** \} */

/** \name MAC_HW_FEATURE1 - FIFO sizing, read back from the integration
 *  \{ */
#define ETH_EQOS_HW_FEAT1_RXFIFO_SHIFT  (0U)           /**< Rx FIFO field.   */
#define ETH_EQOS_HW_FEAT1_RXFIFO_MASK   (0x0000001FUL) /**< Rx FIFO field.   */
#define ETH_EQOS_HW_FEAT1_TXFIFO_SHIFT  (6U)           /**< Tx FIFO field.   */
#define ETH_EQOS_HW_FEAT1_TXFIFO_MASK   (0x000007C0UL) /**< Tx FIFO field.   */
/** \} */

/** \name MAC_MDIO_ADDRESS
 *  \{ */
#define ETH_EQOS_MDIO_ADDR_GB           (0x00000001UL) /**< Busy, self-clear.*/
#define ETH_EQOS_MDIO_ADDR_C45E         (0x00000002UL) /**< Clause 45 enable.*/
#define ETH_EQOS_MDIO_ADDR_GOC_0        (0x00000004UL) /**< Command bit 0.   */
#define ETH_EQOS_MDIO_ADDR_GOC_1        (0x00000008UL) /**< Command bit 1.   */
#define ETH_EQOS_MDIO_ADDR_CR_SHIFT     (8U)           /**< Clock range.     */
#define ETH_EQOS_MDIO_ADDR_CR_MASK      (0x00000F00UL) /**< Clock range.     */
#define ETH_EQOS_MDIO_ADDR_RDA_SHIFT    (16U)          /**< Register addr.   */
#define ETH_EQOS_MDIO_ADDR_RDA_MASK     (0x001F0000UL) /**< Register addr.   */
#define ETH_EQOS_MDIO_ADDR_PA_SHIFT     (21U)          /**< PHY address.     */
#define ETH_EQOS_MDIO_ADDR_PA_MASK      (0x03E00000UL) /**< PHY address.     */
/** \} */

/** \name MDIO operation command
 *
 *  GOC is a two-bit command, but the register splits it into GOC_0 at bit 2
 *  and GOC_1 at bit 3, so it has to be assembled by hand. 00 is reserved and
 *  10 is clause-45 only, which C45E = 0 disables.
 *  \{ */
/** GOC = 01, write the value in MAC_MDIO_DATA to the addressed register. */
#define ETH_EQOS_MDIO_GOC_WRITE     (ETH_EQOS_MDIO_ADDR_GOC_0)
/** GOC = 11, read the addressed register into MAC_MDIO_DATA. */
#define ETH_EQOS_MDIO_GOC_READ      (ETH_EQOS_MDIO_ADDR_GOC_0 | \
                                     ETH_EQOS_MDIO_ADDR_GOC_1)
/** \} */

/** \name MAC_MDIO_DATA
 *  \{ */
#define ETH_EQOS_MDIO_DATA_GD_MASK      (0x0000FFFFUL) /**< 16-bit payload.  */
/** \} */

/** \name MAC_ADDRESS0_HIGH
 *  \{ */
#define ETH_EQOS_MAC_ADDR_HI_MASK       (0x0000FFFFUL) /**< Octets 4 and 5.  */
#define ETH_EQOS_MAC_ADDR_HI_AE         (0x80000000UL) /**< Address enable.  */
/** \} */

/** \name MTL_TXQ0_OPERATION_MODE
 *  \{ */
#define ETH_EQOS_MTL_TXQ_FTQ            (0x00000001UL) /**< Flush the queue. */
#define ETH_EQOS_MTL_TXQ_TSF            (0x00000002UL) /**< Store-and-fwd.   */
#define ETH_EQOS_MTL_TXQ_TXQEN_SHIFT    (2U)           /**< Queue enable.    */
#define ETH_EQOS_MTL_TXQ_TXQEN_MASK     (0x0000000CUL) /**< Queue enable.    */
#define ETH_EQOS_MTL_TXQ_TQS_SHIFT      (16U)          /**< Queue size.      */
#define ETH_EQOS_MTL_TXQ_TQS_MASK       (0x001F0000UL) /**< Queue size.      */
/** Queue enabled. 00 = disabled, 01 = enabled for AV, 10 = enabled. */
#define ETH_EQOS_MTL_TXQ_ENABLED        (2UL)
/** \} */

/** \name MTL_RXQ0_OPERATION_MODE
 *  \{ */
#define ETH_EQOS_MTL_RXQ_FUP            (0x00000008UL) /**< Fwd undersized.  */
#define ETH_EQOS_MTL_RXQ_FEP            (0x00000010UL) /**< Fwd errored.     */
#define ETH_EQOS_MTL_RXQ_RSF            (0x00000020UL) /**< Store-and-fwd.   */
#define ETH_EQOS_MTL_RXQ_EHFC           (0x00000080UL) /**< Hw flow control. */
#define ETH_EQOS_MTL_RXQ_RQS_SHIFT      (20U)          /**< Queue size.      */
#define ETH_EQOS_MTL_RXQ_RQS_MASK       (0x01F00000UL) /**< Queue size.      */
/** \} */

/** \name DMA_MODE
 *  \{ */
#define ETH_EQOS_DMA_MODE_SWR           (0x00000001UL) /**< Software reset.  */

/**
 * \brief DMA_MODE.INTM = 1: per-channel interrupt lines are levels.
 *
 * \details
 * INTM selects how the DMA drives its interrupt outputs.
 *   0 (reset) the per-channel transmit and receive lines are PULSES, and
 *             every completion ALSO asserts the common line - EMAC_0, IRQ
 *             105 on this part.
 *   1         the per-channel lines are LEVELS, de-asserted when software
 *             clears the corresponding RI or TI, and the common line is not
 *             asserted for packet-transfer completions at all.
 *
 * One is written because it removes a latent trap: at the reset value every received frame also
 * asserts IRQ 105, which is harmless only for as long as nobody enables that
 * vector. An application that enables the common interrupt without providing
 * a handler would hang in the default handler on its first frame, with the
 * cause nowhere near the symptom.
 *
 * A level is also the safer shape for the acknowledge this driver performs:
 * a pulse that arrives while the handler is between its status read and its
 * write-one-to-clear has nothing left to re-assert, whereas a level does.
 */
#define ETH_EQOS_DMA_MODE_INTM_LEVEL    (0x00010000UL) /**< INTM = 1.        */
/** \} */

/** \name DMA_SYSBUS_MODE
 *  \{ */
#define ETH_EQOS_DMA_SYSBUS_FB          (0x00000001UL) /**< Fixed burst.     */
#define ETH_EQOS_DMA_SYSBUS_AAL         (0x00001000UL) /**< Aligned beats.   */
/** \} */

/** \name DMA_CH0_CONTROL
 *  \{ */
#define ETH_EQOS_DMA_CH_CTRL_DSL_SHIFT  (18U)          /**< Skip length.     */
#define ETH_EQOS_DMA_CH_CTRL_DSL_MASK   (0x001C0000UL) /**< Skip length.     */
/** \} */

/** \name DMA_CH0_TX_CONTROL
 *  \{ */
#define ETH_EQOS_DMA_CH_TX_ST           (0x00000001UL) /**< Start transmit.  */
#define ETH_EQOS_DMA_CH_TX_PBL_SHIFT    (16U)          /**< Burst length.    */
#define ETH_EQOS_DMA_CH_TX_PBL_MASK     (0x003F0000UL) /**< Burst length.    */
/** \} */

/** \name DMA_CH0_RX_CONTROL
 *  \{ */
#define ETH_EQOS_DMA_CH_RX_SR           (0x00000001UL) /**< Start receive.   */
/**
 * Receive buffer size, shift. The field is 14 bits wide but starts at bit 1,
 * so the size in octets is written shifted left by one and its two low bits
 * are implicitly zero - which is why the buffer size must be a multiple of
 * four, and why ETH_CFG_BUFFER_SIZE is asserted to be so.
 */
#define ETH_EQOS_DMA_CH_RX_RBSZ_SHIFT   (1U)
/** Receive buffer size, mask covering bits 14:1. */
#define ETH_EQOS_DMA_CH_RX_RBSZ_MASK    (0x00007FFEUL)
#define ETH_EQOS_DMA_CH_RX_PBL_SHIFT    (16U)          /**< Burst length.    */
#define ETH_EQOS_DMA_CH_RX_PBL_MASK     (0x003F0000UL) /**< Burst length.    */
/** \} */

/** \name DMA_CH0_INTERRUPT_ENABLE
 *
 *  Only the two receive bits are named, because they are the only two this
 *  driver ever sets. NIS is a summary of the normal causes whose individual
 *  enable is set, so RIE decides what NIE is a summary of: with RIE alone,
 *  a transmit completion cannot raise the line.
 *  \{ */
#define ETH_EQOS_DMA_CH_IE_RIE          (0x00000040UL) /**< Rx complete.     */
#define ETH_EQOS_DMA_CH_IE_NIE          (0x00008000UL) /**< Normal summary.  */
/** \} */

/** \name DMA_CH0_STATUS - write one to clear
 *  \{ */
#define ETH_EQOS_DMA_CH_STAT_TI         (0x00000001UL) /**< Tx complete.     */
#define ETH_EQOS_DMA_CH_STAT_TPS        (0x00000002UL) /**< Tx stopped.      */
#define ETH_EQOS_DMA_CH_STAT_TBU        (0x00000004UL) /**< Tx buf unavail.  */
#define ETH_EQOS_DMA_CH_STAT_RI         (0x00000040UL) /**< Rx complete.     */
#define ETH_EQOS_DMA_CH_STAT_RBU        (0x00000080UL) /**< Rx buf unavail.  */
#define ETH_EQOS_DMA_CH_STAT_RPS        (0x00000100UL) /**< Rx stopped.      */
#define ETH_EQOS_DMA_CH_STAT_FBE        (0x00001000UL) /**< Fatal bus error. */
#define ETH_EQOS_DMA_CH_STAT_AIS        (0x00004000UL) /**< Abnormal summary.*/
#define ETH_EQOS_DMA_CH_STAT_NIS        (0x00008000UL) /**< Normal summary.  */
/** Every write-one-to-clear bit, used to start from a known state. */
#define ETH_EQOS_DMA_CH_STAT_CLEAR_ALL  (0x00003FFFUL | \
                                         ETH_EQOS_DMA_CH_STAT_AIS | \
                                         ETH_EQOS_DMA_CH_STAT_NIS)
/** \} */

/** \name DMA_CH0_TXDESC_RING_LENGTH / DMA_CH0_RXDESC_RING_LENGTH
 *  \{ */
#define ETH_EQOS_DMA_CH_RING_LEN_MASK   (0x000003FFUL) /**< Holds N minus 1. */
/** \} */

/* ====================================================================== */
/* Normal descriptor format                                               */
/* ====================================================================== */

/** \name Transmit descriptor, format written by software
 *
 *  TDES0 holds the buffer address. TDES1 is the second buffer address and is
 *  unused here, because one buffer always holds a whole frame.
 *  \{ */
/** TDES2 bits 13:0 - length of buffer 1 in octets. */
#define ETH_EQOS_TDES2_B1L_MASK     (0x00003FFFUL)
/** TDES2 bit 31 - interrupt on completion. Sets DMA_CH0_STATUS.TI. */
#define ETH_EQOS_TDES2_IOC          (0x80000000UL)
/** TDES3 bit 31 - OWN. Set last; see the file header. */
#define ETH_EQOS_TDES3_OWN          (0x80000000UL)
/** TDES3 bit 29 - first descriptor of the frame. */
#define ETH_EQOS_TDES3_FD           (0x20000000UL)
/** TDES3 bit 28 - last descriptor of the frame. */
#define ETH_EQOS_TDES3_LD           (0x10000000UL)
/** TDES3 bits 17:16 - checksum insertion control. Zero disables offload. */
#define ETH_EQOS_TDES3_CIC_SHIFT    (16U)
/** TDES3 bits 17:16 - checksum insertion control mask. */
#define ETH_EQOS_TDES3_CIC_MASK     (0x00030000UL)
/** TDES3 bits 14:0 - total frame length, all buffers of the frame. */
#define ETH_EQOS_TDES3_FL_MASK      (0x00007FFFUL)
/** \} */

/** \name Transmit descriptor, format written back by the DMA
 *  \{ */
/** TDES3 bit 15 - error summary. Set if any transmit error bit is set. */
#define ETH_EQOS_TDES3_ES           (0x00008000UL)
/** \} */

/** \name Receive descriptor, format written by software
 *  \{ */
/** RDES3 bit 31 - OWN. Set to arm the descriptor for the DMA. */
#define ETH_EQOS_RDES3_OWN          (0x80000000UL)
/** RDES3 bit 30 - interrupt on completion. Sets DMA_CH0_STATUS.RI. */
#define ETH_EQOS_RDES3_IOC          (0x40000000UL)
/** RDES3 bit 24 - buffer 1 address is valid. Without it the DMA has no
 *  memory to write into and the frame is discarded. */
#define ETH_EQOS_RDES3_BUF1V        (0x01000000UL)
/** \} */

/** \name Receive descriptor, format written back by the DMA
 *  \{ */
/** RDES3 bit 29 - first descriptor of the frame. */
#define ETH_EQOS_RDES3_FD           (0x20000000UL)
/** RDES3 bit 28 - last descriptor of the frame. */
#define ETH_EQOS_RDES3_LD           (0x10000000UL)
/** RDES3 bit 15 - error summary: CRC, giant, watchdog, dribble, overflow. */
#define ETH_EQOS_RDES3_ES           (0x00008000UL)
/** RDES3 bits 14:0 - packet length, including the FCS in this driver. */
#define ETH_EQOS_RDES3_PL_MASK      (0x00007FFFUL)
/** \} */

/* ====================================================================== */
/* Local constants                                                        */
/* ====================================================================== */

/** Octets of frame check sequence the MAC appends and the wire carries. */
#define ETH_MAC_FCS_LEN                 (4U)

/** Highest MDC frequency permitted by IEEE 802.3 clause 22, in hertz. */
#define ETH_MAC_MDC_MAX_HZ              (2500000UL)

/** Largest legal clause-22 PHY address. */
#define ETH_MAC_PHY_ADDR_MAX            (31U)

/** Largest legal clause-22 register number. */
#define ETH_MAC_PHY_REG_MAX             (31U)

/** Words the DMA skips between descriptors; four words is 16 octets. */
#define ETH_MAC_DESC_SKIP_WORDS         (4U)

/** Octets from one descriptor to the next, equal to one cache line. */
#define ETH_MAC_DESC_STRIDE             (32U)

/** Programmable burst length for both DMA engines, in beats. */
#define ETH_MAC_DMA_PBL                 (8UL)

/**
 * Value written to DMA_CH0_INTERRUPT_ENABLE.
 *
 * Zero in the polled build, which is what makes that build behave exactly as
 * it did before the interrupt option existed: the IOC bits in the descriptors
 * still raise TI and RI in DMA_CH0_STATUS, where a debugger can watch them,
 * but no line ever reaches the interrupt controller.
 *
 * With ETH_CFG_ENABLE_RX_INTERRUPT the receive cause and the normal summary
 * are enabled and nothing else. Transmit completion is left polled on purpose
 * - it is not on the critical path, and every extra cause is another piece of
 * state shared between two contexts. Receive-buffer-unavailable is left
 * polled too: it is a software fault to be counted, handled by
 * Eth_Mac_RxCheckOverflow() in the main loop, and it fires exactly when the
 * ring is starved, which is the worst moment to add interrupt load.
 */
#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
#define ETH_MAC_DMA_CH0_IE      (ETH_EQOS_DMA_CH_IE_RIE | \
                                 ETH_EQOS_DMA_CH_IE_NIE)
#else
#define ETH_MAC_DMA_CH0_IE      (0UL)
#endif

/**
 * Status bits Eth_Mac_RxIrqHandler() acknowledges.
 *
 * Exactly the causes ETH_MAC_DMA_CH0_IE enables, and no others: a handler
 * that cleared more than it enabled would swallow conditions the polled path
 * is responsible for reporting, and one that cleared less would leave the
 * line asserted and storm.
 */
#define ETH_MAC_RX_IRQ_ACK_MASK (ETH_EQOS_DMA_CH_STAT_RI | \
                                 ETH_EQOS_DMA_CH_STAT_NIS)

/** Octets per MTL queue-size block; TQS and RQS count these minus one. */
#define ETH_MAC_QUEUE_BLOCK_BYTES       (256UL)

/** Smallest FIFO the MAC_HW_FEATURE1 encoding can express, in octets. */
#define ETH_MAC_FIFO_MIN_BYTES          (128UL)

/**
 * Largest MAC_HW_FEATURE1 FIFO encoding this driver will act on.
 *
 * The field is five bits wide, but the size is 128 << n octets, so an
 * unclamped shift of a corrupt read would overflow a 32-bit value and produce
 * an undefined result. 16 is 8 Mbyte - far beyond any real integration.
 */
#define ETH_MAC_FIFO_ENC_MAX            (16UL)

/*
 * The table is static, and \ref cannot name a static file-scope object in C -
 * Doxygen documents it but keeps it out of the reference namespace. The #
 * autolink form below does find it, and produces the same hyperlink.
 */
/** Number of entries in #Eth_MacMdioClockTable. */
#define ETH_MAC_MDIO_TABLE_LEN \
    (sizeof(Eth_MacMdioClockTable) / sizeof(Eth_MacMdioClockTable[0]))

/**
 * Transmit descriptors software may hold at once.
 *
 * The tail pointer tells the DMA where the usable part of the ring ends, and
 * it can never be allowed to coincide with a descriptor the engine is still
 * working on. Keeping one transmit slot permanently free removes the
 * ambiguity between "ring full" and "ring empty", both of which would
 * otherwise put the tail pointer on top of the current descriptor.
 */
#define ETH_MAC_TX_USABLE               (ETH_CFG_TX_RING_LEN - 1U)

ETH_STATIC_ASSERT(ETH_MAC_TX_USABLE >= 1U, tx_ring_usable);
ETH_STATIC_ASSERT(ETH_MAC_ADDR_LEN == 6U, mac_addr_len_six);
ETH_STATIC_ASSERT(ETH_CFG_BUFFER_SIZE >= (ETH_FRAME_MAX + ETH_MAC_FCS_LEN),
                  buffer_holds_fcs);
ETH_STATIC_ASSERT((ETH_CFG_BUFFER_SIZE % 4U) == 0U, rbsz_multiple_of_four);
ETH_STATIC_ASSERT(ETH_CFG_BUFFER_SIZE <= 16383U, rbsz_field_fits);
ETH_STATIC_ASSERT(ETH_CFG_RX_RING_LEN <= 1024U, rx_ring_fits_hw);
ETH_STATIC_ASSERT(ETH_CFG_TX_RING_LEN <= 1024U, tx_ring_fits_hw);

/* ====================================================================== */
/* Types                                                                  */
/* ====================================================================== */

/**
 * \brief One DWC_EQOS normal descriptor, padded to a full cache line.
 *
 * \details
 * The hardware reads and writes \c des0 to \c des3. The DMA is told by
 * DMA_CH0_CONTROL.DSL to step over \c pad, which exists purely so that each
 * descriptor owns a private 32-octet cache line. All four live words are
 * volatile because the DMA changes them behind the compiler's back.
 */
typedef struct
{
    volatile uint32_t des0;   /**< Buffer 1 address.                        */
    volatile uint32_t des1;   /**< Buffer 2 address; unused, always zero.   */
    volatile uint32_t des2;   /**< Lengths and control on transmit.         */
    volatile uint32_t des3;   /**< OWN, framing bits, length and status.    */
    uint32_t pad[ETH_MAC_DESC_SKIP_WORDS]; /**< Skipped by the DMA via DSL. */
} Eth_EqosDescType;

ETH_STATIC_ASSERT(sizeof(Eth_EqosDescType) == ETH_MAC_DESC_STRIDE,
                  desc_stride_matches_dsl);

/** \brief Lifecycle state, used to reject calls made out of order. */
typedef enum
{
    ETH_MAC_STATE_UNINIT = 0, /**< Nothing configured; registers untouched. */
    ETH_MAC_STATE_STOPPED,    /**< Configured, engines idle.                */
    ETH_MAC_STATE_RUNNING     /**< Transmitting and receiving.              */
} Eth_MacStateType;

/**
 * \brief One row of the MDIO clock divider table.
 *
 * \details
 * MAC_MDIO_ADDRESS.CR selects a fixed divider applied to the CSR clock to
 * produce MDC. The encoding is not monotonic in the field value, which is why
 * it is written out as data rather than computed.
 */
typedef struct
{
    uint32_t minHz;   /**< Lowest CSR clock this row covers, inclusive.     */
    uint32_t maxHz;   /**< Lowest CSR clock it does not cover, exclusive.   */
    uint32_t cr;      /**< Value for the CR field.                          */
    uint32_t divider; /**< MDC equals the CSR clock divided by this.        */
} Eth_MacMdioClockRangeType;

/* ====================================================================== */
/* File-scope data                                                        */
/* ====================================================================== */

/**
 * \brief CSR clock ranges and their MDIO dividers.
 *
 * \details
 * Taken from the DWC_EQOS databook description of MAC_MDIO_ADDRESS.CR:
 *
 * <pre>
 *   CR    CSR clock range        divider    MDC at the top of the range
 *   0000  60  MHz .. 100 MHz      / 42       2.38 MHz
 *   0001  100 MHz .. 150 MHz      / 62       2.42 MHz
 *   0010  20  MHz ..  35 MHz      / 16       2.19 MHz
 *   0011  35  MHz ..  60 MHz      / 26       2.31 MHz
 *   0100  150 MHz .. 250 MHz      / 102      2.45 MHz
 *   0101  250 MHz .. 300 MHz      / 124      2.42 MHz
 *   0110  300 MHz .. 500 MHz      / 204      2.45 MHz
 *   0111  500 MHz .. 800 MHz      / 324      2.47 MHz
 * </pre>
 *
 * The rows are ordered by increasing divider, not by increasing CR, so that
 * Eth_Mac_MdioClockRange() can walk forward to a slower MDC if the selected
 * row would exceed the clause-22 limit.
 *
 * \note Confirm this table against the reference manual for the device in
 *       hand before trusting it on new silicon. An integrator is free to
 *       document a subset, and a wrong divider either overclocks MDC - which
 *       fails as intermittent, address-dependent MDIO reads - or merely makes
 *       it slow, which is harmless.
 */
static const Eth_MacMdioClockRangeType Eth_MacMdioClockTable[] =
{
    {  20000000UL,  35000000UL, 2UL,  16UL },
    {  35000000UL,  60000000UL, 3UL,  26UL },
    {  60000000UL, 100000000UL, 0UL,  42UL },
    { 100000000UL, 150000000UL, 1UL,  62UL },
    { 150000000UL, 250000000UL, 4UL, 102UL },
    { 250000000UL, 300000000UL, 5UL, 124UL },
    { 300000000UL, 500000000UL, 6UL, 204UL },
    { 500000000UL, 800000000UL, 7UL, 324UL }
};

/** Current lifecycle state. */
static Eth_MacStateType Eth_MacState = ETH_MAC_STATE_UNINIT;

/** MAC register base, latched from the port at initialisation. */
static uint32_t Eth_MacBase = 0UL;

/** CR field, pre-shifted, rewritten into every MDIO command. */
static uint32_t Eth_MacMdioCr = 0UL;

/** Station address, kept so it can be reprogrammed after a reset. */
static Eth_MacAddrType Eth_MacAddress;

/** Counters returned by Eth_Mac_GetStats(). */
static Eth_MacStatsType Eth_MacStats;

/*
 * Descriptor rings and DMA buffers.
 *
 * All four objects land in .bss. The linker script must place .bss in memory
 * the Ethernet DMA can reach; on a part with a tightly coupled RAM that the
 * peripheral bus cannot see, that is not automatic, and the symptom is a MAC
 * that reports transmit completion while nothing appears on the wire.
 */

/** Transmit descriptor ring, one cache line per descriptor. */
static Eth_EqosDescType Eth_MacTxDesc[ETH_CFG_TX_RING_LEN] ETH_MAC_DMA_ALIGN;

/** Receive descriptor ring, one cache line per descriptor. */
static Eth_EqosDescType Eth_MacRxDesc[ETH_CFG_RX_RING_LEN] ETH_MAC_DMA_ALIGN;

/** Transmit frame buffers, one per descriptor. */
static uint8_t Eth_MacTxBuf[ETH_CFG_TX_RING_LEN][ETH_CFG_BUFFER_SIZE]
    ETH_MAC_DMA_ALIGN;

/** Receive frame buffers, one per descriptor. */
static uint8_t Eth_MacRxBuf[ETH_CFG_RX_RING_LEN][ETH_CFG_BUFFER_SIZE]
    ETH_MAC_DMA_ALIGN;

/** True while a transmit buffer is lent out and not yet transmitted. */
static bool Eth_MacTxLent[ETH_CFG_TX_RING_LEN];

/** True while a transmit descriptor is owned by the DMA. */
static bool Eth_MacTxPending[ETH_CFG_TX_RING_LEN];

/** Next transmit slot to lend. */
static uint32_t Eth_MacTxWrite;

/** Oldest transmit slot not yet reclaimed. */
static uint32_t Eth_MacTxRead;

/** Transmit slots that are lent or pending, so unavailable. */
static uint32_t Eth_MacTxUsed;

/** True while a receive buffer is lent to the caller. */
static bool Eth_MacRxLent[ETH_CFG_RX_RING_LEN];

/** Next receive descriptor to examine. */
static uint32_t Eth_MacRxRead;

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
/**
 * \brief Set by Eth_Mac_RxIrqHandler(), cleared by Eth_Mac_ConsumeRxEvent().
 *
 * \details
 * The one object this driver shares between two contexts. volatile because
 * the writer is an interrupt the compiler cannot see, so a main loop that
 * spins on it must reload it rather than hoist it into a register. A bool is
 * a single aligned byte, so neither the set nor the clear can be seen
 * half-done; the ordering hazards that remain are described on
 * Eth_Mac_ConsumeRxEvent() in the header.
 */
static volatile bool Eth_MacRxEvent = false;

/** Notification called from the handler, or NULL when none is registered. */
static volatile Eth_MacRxNotifyFn Eth_MacRxNotify = NULL;
#endif

/**
 * \brief MDIO accessors handed to a PHY driver.
 *
 * \details
 * Defined here rather than in the PHY, so that PHY code never names the MAC.
 */
const Eth_PhyMdioType Eth_Mac_MdioOps =
{
    &Eth_Mac_MdioRead,
    &Eth_Mac_MdioWrite
};

/* ====================================================================== */
/* Statistics                                                             */
/* ====================================================================== */

/**
 * \brief Increment a counter, or expand to nothing.
 *
 * \details
 * The counter block exists either way, because Eth_Mac_GetStats() must return
 * a valid pointer; only the updates disappear.
 */
#if (ETH_CFG_ENABLE_STATS != 0)
#define ETH_MAC_STAT_INC(field)     do { (Eth_MacStats.field)++; } while (false)

/** \brief Accumulate bits into a counter field. See ETH_MAC_STAT_INC. */
#define ETH_MAC_STAT_OR(field, bits)                                             do { (Eth_MacStats.field) |= (uint32_t)(bits); } while (false)
#else
#define ETH_MAC_STAT_INC(field)     do { } while (false)
#define ETH_MAC_STAT_OR(field, bits)                                             do { (void)(bits); } while (false)
#endif

/* ====================================================================== */
/* Register access                                                        */
/* ====================================================================== */

/**
 * \brief Read a MAC register.
 * \param[in] offset Byte offset from the base address.
 * \return Register contents.
 */
static uint32_t Eth_Mac_RegRead(uint32_t offset)
{
    /* MISRA deviation: Rule 11.4 (integer to pointer conversion). A
     * memory-mapped register cannot be reached any other way, and the base
     * address is not a compile-time constant because it comes from the port. */
    const volatile uint32_t *reg =
        (const volatile uint32_t *)(Eth_MacBase + offset);

    return *reg;
}

/**
 * \brief Write a MAC register.
 * \param[in] offset Byte offset from the base address.
 * \param[in] value  Value to store.
 */
static void Eth_Mac_RegWrite(uint32_t offset, uint32_t value)
{
    /* MISRA deviation: Rule 11.4, as for Eth_Mac_RegRead. */
    volatile uint32_t *reg = (volatile uint32_t *)(Eth_MacBase + offset);

    *reg = value;
}

/**
 * \brief Clear then set bits in a MAC register.
 *
 * \param[in] offset    Byte offset from the base address.
 * \param[in] clearMask Bits to clear before setting.
 * \param[in] setMask   Bits to set.
 *
 * \note Read-modify-write is not atomic. Every caller runs from the single
 *       context that owns this driver, so no bit is lost. This is precisely
 *       why Eth_Mac_RxIrqHandler() does not use this function: it acknowledges
 *       DMA_CH0_STATUS with a plain write of the write-one-to-clear bits it
 *       read as set, which cannot lose a bit the main loop set and needs no
 *       critical section. Any future interrupt work that needs a read-modify-
 *       write on a MAC register does need one.
 */
static void Eth_Mac_RegModify(uint32_t offset,
                              uint32_t clearMask,
                              uint32_t setMask)
{
    uint32_t value = Eth_Mac_RegRead(offset);

    value &= ~clearMask;
    value |= setMask;
    Eth_Mac_RegWrite(offset, value);
}

/**
 * \brief Poll a register until every bit of a mask reads zero.
 *
 * \param[in] offset Byte offset of the register.
 * \param[in] mask   Bits that must all become zero.
 *
 * \return ETH_OK if the bits cleared, ETH_E_TIMEOUT after
 *         ETH_CFG_HW_SPIN_LIMIT polls.
 *
 * \note Bounded on purpose. Several of these bits - the DMA software reset in
 *       particular - never clear at all when a clock the block depends on is
 *       stopped, so an unbounded wait would wedge the whole program with no
 *       diagnostic. A timeout at least reaches the caller.
 */
static Eth_ReturnType Eth_Mac_WaitClear(uint32_t offset, uint32_t mask)
{
    Eth_ReturnType ret = ETH_E_TIMEOUT;
    uint32_t spin = ETH_CFG_HW_SPIN_LIMIT;

    while (spin > 0UL)
    {
        if ((Eth_Mac_RegRead(offset) & mask) == 0UL)
        {
            ret = ETH_OK;
            spin = 0UL;
        }
        else
        {
            spin--;
        }
    }

    return ret;
}

/* ====================================================================== */
/* Address helpers                                                        */
/* ====================================================================== */

/**
 * \brief Copy a MAC address.
 *
 * \param[out] dst Destination.
 * \param[in]  src Source.
 *
 * \note Written out octet by octet on purpose. A six-iteration copy loop is
 *       recognised by every optimising compiler and turned into a call to
 *       memmove(), which drags a C library dependency into an image that may
 *       well not link one. Six assignments cost nothing and leave the
 *       translation unit self-contained.
 */
static void Eth_Mac_CopyAddr(Eth_MacAddrType *dst, const Eth_MacAddrType *src)
{
    dst->octet[0] = src->octet[0];
    dst->octet[1] = src->octet[1];
    dst->octet[2] = src->octet[2];
    dst->octet[3] = src->octet[3];
    dst->octet[4] = src->octet[4];
    dst->octet[5] = src->octet[5];
}

/**
 * \brief Convert an object address into the value a descriptor field holds.
 *
 * \param[in] ptr Address of a descriptor or a DMA buffer.
 * \return Same address as a 32-bit integer.
 *
 * \note The DWC_EQOS masters the same address space the core sees on every
 *       integration this driver targets, so no translation is applied. A
 *       device that placed an IOMMU or an address offset between the two
 *       would need that mapping added here and nowhere else.
 *
 * MISRA deviation: Rule 11.4 (pointer to integer conversion). The hardware
 * register is defined as a 32-bit address and there is no alternative.
 */
static uint32_t Eth_Mac_DmaAddr(const void *ptr)
{
    return (uint32_t)(uintptr_t)ptr;
}

/**
 * \brief Address of one transmit descriptor, for the tail pointer.
 * \param[in] index Ring index.
 * \return Descriptor address as the DMA sees it.
 */
static uint32_t Eth_Mac_TxDescAddr(uint32_t index)
{
    return Eth_Mac_DmaAddr(&Eth_MacTxDesc[index]);
}

/**
 * \brief One-past-the-end address of the receive ring.
 *
 * \details
 * Used as the receive tail pointer at all times. The DMA stops fetching when
 * the tail pointer equals the descriptor it is about to use, so any address
 * inside the ring risks being read as "no descriptors available" at the exact
 * moment every descriptor has in fact been replenished. An address one
 * descriptor past the end of the ring can never equal a current pointer, so
 * the OWN bit alone decides availability - which is what it is there for.
 * Writing this register also restarts a receive engine that had suspended.
 *
 * \return Address immediately after the last receive descriptor.
 */
static uint32_t Eth_Mac_RxTailSentinel(void)
{
    return Eth_Mac_DmaAddr(&Eth_MacRxDesc[0]) +
           ((uint32_t)ETH_CFG_RX_RING_LEN * ETH_MAC_DESC_STRIDE);
}

/**
 * \brief Advance a ring index, wrapping at the ring length.
 * \param[in] index  Current index.
 * \param[in] length Ring length; a power of two by configuration.
 * \return Next index.
 */
static uint32_t Eth_Mac_NextIndex(uint32_t index, uint32_t length)
{
    return (index + 1UL) & (length - 1UL);
}

/* ====================================================================== */
/* MDIO                                                                   */
/* ====================================================================== */

/**
 * \brief Choose the MAC_MDIO_ADDRESS.CR value for a CSR clock.
 *
 * \param[in] csrHz CSR clock frequency in hertz.
 * \return CR field value, not yet shifted into position.
 *
 * \details
 * Picks the row of #Eth_MacMdioClockTable covering \p csrHz, then walks
 * towards larger dividers until MDC is at or below the clause-22 limit. A
 * clock below the lowest row uses the smallest divider, which cannot exceed
 * the limit anyway; a clock above the highest row uses the largest.
 */
static uint32_t Eth_Mac_MdioClockRange(uint32_t csrHz)
{
    uint32_t index = 0UL;
    uint32_t i;

    /* The rows are disjoint, so scanning all of them needs no early exit. */
    for (i = 0UL; i < (uint32_t)ETH_MAC_MDIO_TABLE_LEN; i++)
    {
        if ((csrHz >= Eth_MacMdioClockTable[i].minHz) &&
            (csrHz < Eth_MacMdioClockTable[i].maxHz))
        {
            index = i;
        }
    }

    if (csrHz >= Eth_MacMdioClockTable[ETH_MAC_MDIO_TABLE_LEN - 1UL].maxHz)
    {
        index = (uint32_t)ETH_MAC_MDIO_TABLE_LEN - 1UL;
    }

    while ((index < ((uint32_t)ETH_MAC_MDIO_TABLE_LEN - 1UL)) &&
           ((csrHz / Eth_MacMdioClockTable[index].divider) >
            ETH_MAC_MDC_MAX_HZ))
    {
        index++;
    }

    return Eth_MacMdioClockTable[index].cr;
}

/**
 * \brief Issue one clause-22 MDIO transfer and wait for it to finish.
 *
 * \param[in] phyAddr PHY address.
 * \param[in] reg     Register number.
 * \param[in] goc     ETH_EQOS_MDIO_GOC_READ or ETH_EQOS_MDIO_GOC_WRITE.
 *
 * \return ETH_OK, or ETH_E_TIMEOUT if GB never cleared.
 *
 * \pre For a write, MAC_MDIO_DATA already holds the value. The DWC_EQOS
 *      samples the data register when GB is set, so writing it afterwards
 *      sends whatever was there before.
 */
static Eth_ReturnType Eth_Mac_MdioTransfer(uint8_t phyAddr,
                                           uint8_t reg,
                                           uint32_t goc)
{
    Eth_ReturnType ret;
    uint32_t cmd;

    /* A transfer left running by a previous caller has to finish first;
     * writing the command register while GB is set is undefined. */
    ret = Eth_Mac_WaitClear(ETH_EQOS_REG_MAC_MDIO_ADDRESS,
                            ETH_EQOS_MDIO_ADDR_GB);

    if (ret == ETH_OK)
    {
        cmd = Eth_MacMdioCr;
        cmd |= ((uint32_t)phyAddr << ETH_EQOS_MDIO_ADDR_PA_SHIFT) &
               ETH_EQOS_MDIO_ADDR_PA_MASK;
        cmd |= ((uint32_t)reg << ETH_EQOS_MDIO_ADDR_RDA_SHIFT) &
               ETH_EQOS_MDIO_ADDR_RDA_MASK;
        cmd |= goc;

        /* C45E stays clear: this is a clause-22 bus, and with clause 45
         * enabled the RDA field would be reinterpreted as a device address
         * and every access would go to the wrong place. */
        cmd &= ~ETH_EQOS_MDIO_ADDR_C45E;

        /* GB is written in the same store as the rest of the command; the
         * hardware latches the whole register at once. */
        Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_MDIO_ADDRESS,
                         cmd | ETH_EQOS_MDIO_ADDR_GB);

        ret = Eth_Mac_WaitClear(ETH_EQOS_REG_MAC_MDIO_ADDRESS,
                                ETH_EQOS_MDIO_ADDR_GB);
    }

    return ret;
}

Eth_ReturnType Eth_Mac_MdioRead(uint8_t phyAddr, uint8_t reg, uint16_t *value)
{
    Eth_ReturnType ret;

    if ((value == NULL) ||
        (phyAddr > (uint8_t)ETH_MAC_PHY_ADDR_MAX) ||
        (reg > (uint8_t)ETH_MAC_PHY_REG_MAX))
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_MacState == ETH_MAC_STATE_UNINIT)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        ret = Eth_Mac_MdioTransfer(phyAddr, reg, ETH_EQOS_MDIO_GOC_READ);
        if (ret == ETH_OK)
        {
            *value = (uint16_t)(Eth_Mac_RegRead(ETH_EQOS_REG_MAC_MDIO_DATA) &
                                ETH_EQOS_MDIO_DATA_GD_MASK);
        }
    }

    return ret;
}

/* Analysis suggests internal linkage because the only in-tree caller reaches
 * it through Eth_Mac_MdioOps. It is declared in Eth_Mac_Eqos.h so a bring-up
 * tool or a second PHY driver can drive MDIO directly; making it static would
 * break that contract. Accepted deviation from MISRA C:2012 Rule 8.7. */
/* cppcheck-suppress staticFunction */
Eth_ReturnType Eth_Mac_MdioWrite(uint8_t phyAddr, uint8_t reg, uint16_t value)
{
    Eth_ReturnType ret;

    if ((phyAddr > (uint8_t)ETH_MAC_PHY_ADDR_MAX) ||
        (reg > (uint8_t)ETH_MAC_PHY_REG_MAX))
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_MacState == ETH_MAC_STATE_UNINIT)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        /* Data before command: see the precondition on Eth_Mac_MdioTransfer. */
        Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_MDIO_DATA,
                         (uint32_t)value & ETH_EQOS_MDIO_DATA_GD_MASK);
        ret = Eth_Mac_MdioTransfer(phyAddr, reg, ETH_EQOS_MDIO_GOC_WRITE);
    }

    return ret;
}

/* ====================================================================== */
/* Descriptor ring management                                             */
/* ====================================================================== */

/**
 * \brief Give one receive descriptor back to the DMA.
 *
 * \param[in] index Ring index of the descriptor to arm.
 *
 * \details
 * The order here is not decorative:
 *   -# invalidate the buffer, so that no cache line belonging to it is left
 *      dirty. Invalidate rather than clean: if the core still held a dirty
 *      line over this buffer, a later write-back would land on top of a frame
 *      the DMA had already written and silently corrupt it;
 *   -# write the address words while software still owns the descriptor;
 *   -# barrier, so those words reach memory before ownership changes hands;
 *   -# set OWN, IOC and BUF1V together, which is the moment the descriptor
 *      becomes the DMA's;
 *   -# clean the descriptor out of the cache so the DMA sees it, and barrier
 *      again so the caller's following tail-pointer write is ordered after it.
 */
static void Eth_Mac_RxDescArm(uint32_t index)
{
    Eth_EqosDescType *desc = &Eth_MacRxDesc[index];

    Eth_Port_CacheInvalidate(&Eth_MacRxBuf[index][0],
                             (uint32_t)ETH_CFG_BUFFER_SIZE);

    desc->des0 = Eth_Mac_DmaAddr(&Eth_MacRxBuf[index][0]);
    desc->des1 = 0UL;
    desc->des2 = 0UL;

    ETH_MAC_BARRIER();

    desc->des3 = ETH_EQOS_RDES3_OWN |
                 ETH_EQOS_RDES3_IOC |
                 ETH_EQOS_RDES3_BUF1V;

    Eth_Port_CacheFlush(desc, (uint32_t)sizeof(Eth_EqosDescType));
    ETH_MAC_BARRIER();
}

/**
 * \brief Put both rings and all bookkeeping into their post-reset state.
 *
 * \details
 * Transmit descriptors are zeroed and left owned by software. Receive
 * descriptors are armed immediately, because the receive engine must have
 * somewhere to put the first frame that arrives after Eth_Mac_Start().
 */
static void Eth_Mac_RingsInit(void)
{
    uint32_t i;

    for (i = 0UL; i < (uint32_t)ETH_CFG_TX_RING_LEN; i++)
    {
        Eth_MacTxDesc[i].des0 = 0UL;
        Eth_MacTxDesc[i].des1 = 0UL;
        Eth_MacTxDesc[i].des2 = 0UL;
        Eth_MacTxDesc[i].des3 = 0UL;
        Eth_MacTxLent[i] = false;
        Eth_MacTxPending[i] = false;
    }
    Eth_Port_CacheFlush(&Eth_MacTxDesc[0], (uint32_t)sizeof(Eth_MacTxDesc));

    Eth_MacTxWrite = 0UL;
    Eth_MacTxRead = 0UL;
    Eth_MacTxUsed = 0UL;

    for (i = 0UL; i < (uint32_t)ETH_CFG_RX_RING_LEN; i++)
    {
        Eth_MacRxLent[i] = false;
        Eth_Mac_RxDescArm(i);
    }
    Eth_MacRxRead = 0UL;

    ETH_MAC_BARRIER();
}

/**
 * \brief Reclaim transmit descriptors the DMA has finished with.
 *
 * \details
 * Walks forward from the oldest unreclaimed slot for as long as the DMA has
 * released ownership. Stopping at the first descriptor that still has OWN set
 * is what keeps the ring in order; scanning past it would free a slot whose
 * buffer the DMA is still reading.
 *
 * Skipping this is the classic "sends exactly ring-length frames and then
 * stops" bug, because nothing else ever marks a slot free again.
 */
static void Eth_Mac_ReclaimTx(void)
{
    bool done = false;
    uint32_t index;
    uint32_t status;

    while (!done)
    {
        index = Eth_MacTxRead;

        if ((Eth_MacTxUsed == 0UL) || (!Eth_MacTxPending[index]))
        {
            done = true;
        }
        else
        {
            Eth_Port_CacheInvalidate(&Eth_MacTxDesc[index],
                                     (uint32_t)sizeof(Eth_EqosDescType));
            status = Eth_MacTxDesc[index].des3;

            if ((status & ETH_EQOS_TDES3_OWN) != 0UL)
            {
                /* Still in the DMA's hands; everything behind it is too. */
                done = true;
            }
            else
            {
                if ((status & ETH_EQOS_TDES3_ES) != 0UL)
                {
                    ETH_MAC_STAT_INC(txErrors);
                }
                else
                {
                    ETH_MAC_STAT_INC(txFrames);
                }

                Eth_MacTxPending[index] = false;
                Eth_MacTxUsed--;
                Eth_MacTxRead =
                    Eth_Mac_NextIndex(index, (uint32_t)ETH_CFG_TX_RING_LEN);
            }
        }
    }
}

/**
 * \brief Note and clear a receive-buffer-unavailable condition.
 *
 * \details
 * RBU means a frame arrived with no descriptor owned by the DMA to put it in,
 * so the receive engine suspended. The frame is not necessarily lost: the MTL
 * receive FIFO holds it until the tail pointer is rewritten below, and on the
 * Raspberry Pi bench a wire count matched rxFrames exactly across eight RBU
 * events (see rxDropped in Eth_Mac_Eqos.h). It is the direct consequence of
 * a caller holding on to receive buffers, and it is worth counting separately
 * from a hardware error because the cause is entirely in software.
 *
 * The status bits are write-one-to-clear, so writing back what was read
 * clears exactly the bits that were set and nothing else.
 */
static void Eth_Mac_RxCheckOverflow(void)
{
    uint32_t status = Eth_Mac_RegRead(ETH_EQOS_REG_DMA_CH0_STATUS);
    uint32_t clear = status & (ETH_EQOS_DMA_CH_STAT_RBU |
                               ETH_EQOS_DMA_CH_STAT_RI |
                               ETH_EQOS_DMA_CH_STAT_TI |
                               ETH_EQOS_DMA_CH_STAT_TBU |
                               ETH_EQOS_DMA_CH_STAT_NIS |
                               ETH_EQOS_DMA_CH_STAT_AIS);

    if ((status & ETH_EQOS_DMA_CH_STAT_RBU) != 0UL)
    {
        ETH_MAC_STAT_INC(rxDropped);

        /* Rewriting the tail pointer is what wakes a suspended engine. */
        Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_RXDESC_TAIL,
                         Eth_Mac_RxTailSentinel());
    }

    if (clear != 0UL)
    {
        Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_STATUS, clear);
    }
}

/* ====================================================================== */
/* Block configuration                                                    */
/* ====================================================================== */

/**
 * \brief Turn a MAC_HW_FEATURE1 FIFO encoding into a TQS or RQS field value.
 *
 * \param[in] encoded  Raw field value; the FIFO is 128 << encoded octets.
 * \param[in] fieldMax Largest value the destination field can hold.
 *
 * \return Number of 256-octet blocks minus one, clamped to \p fieldMax.
 *
 * \details
 * Sizing the MTL queues from the hardware feature register rather than from a
 * constant is what lets this file compile unchanged for integrations that
 * configured different FIFO depths. Under-reporting wastes FIFO;
 * over-reporting makes the queue point at memory that does not exist, which
 * shows up as corrupted frames rather than as a clean failure.
 */
static uint32_t Eth_Mac_QueueSizeField(uint32_t encoded, uint32_t fieldMax)
{
    uint32_t enc = encoded;
    uint32_t bytes;
    uint32_t blocks;
    uint32_t result;

    if (enc > ETH_MAC_FIFO_ENC_MAX)
    {
        enc = ETH_MAC_FIFO_ENC_MAX;
    }

    bytes = ETH_MAC_FIFO_MIN_BYTES << enc;
    blocks = bytes / ETH_MAC_QUEUE_BLOCK_BYTES;

    if (blocks == 0UL)
    {
        /* A FIFO smaller than one block still has to be described as one. */
        blocks = 1UL;
    }

    result = blocks - 1UL;
    if (result > fieldMax)
    {
        result = fieldMax;
    }

    return result;
}

/**
 * \brief Configure the MTL transmit and receive queues.
 *
 * \return ETH_OK, or ETH_E_TIMEOUT if the transmit queue flush never
 *         completed.
 *
 * \details
 * Both queues run in store-and-forward. On transmit that means the MAC does
 * not begin sending until the whole frame is in the FIFO, which removes the
 * possibility of an underrun when the DMA is momentarily starved of bus
 * bandwidth. On receive it means a frame is not forwarded until its FCS has
 * been checked, so errored frames are discarded in the MAC instead of being
 * written into a buffer and rejected later.
 */
static Eth_ReturnType Eth_Mac_ConfigureMtl(void)
{
    Eth_ReturnType ret;
    uint32_t feature1;
    uint32_t txq;
    uint32_t rxq;

    /* One queue, strict priority; nothing here uses AV or DCB scheduling. */
    Eth_Mac_RegWrite(ETH_EQOS_REG_MTL_OPERATION_MODE, 0UL);

    /* Receive queue 0 to DMA channel 0. This is the reset value on every
     * integration seen so far, but it is written anyway: a queue mapped to a
     * channel whose descriptors were never programmed simply loses frames. */
    Eth_Mac_RegWrite(ETH_EQOS_REG_MTL_RXQ_DMA_MAP0, 0UL);

    /* Flush anything the queue held from a previous run. FTQ self-clears. */
    Eth_Mac_RegWrite(ETH_EQOS_REG_MTL_TXQ0_OP_MODE, ETH_EQOS_MTL_TXQ_FTQ);
    ret = Eth_Mac_WaitClear(ETH_EQOS_REG_MTL_TXQ0_OP_MODE,
                            ETH_EQOS_MTL_TXQ_FTQ);

    if (ret == ETH_OK)
    {
        feature1 = Eth_Mac_RegRead(ETH_EQOS_REG_MAC_HW_FEATURE1);

        txq = ETH_EQOS_MTL_TXQ_TSF;
        txq |= (ETH_EQOS_MTL_TXQ_ENABLED << ETH_EQOS_MTL_TXQ_TXQEN_SHIFT) &
               ETH_EQOS_MTL_TXQ_TXQEN_MASK;
        txq |= (Eth_Mac_QueueSizeField(
                    (feature1 & ETH_EQOS_HW_FEAT1_TXFIFO_MASK) >>
                        ETH_EQOS_HW_FEAT1_TXFIFO_SHIFT,
                    ETH_EQOS_MTL_TXQ_TQS_MASK >> ETH_EQOS_MTL_TXQ_TQS_SHIFT)
                << ETH_EQOS_MTL_TXQ_TQS_SHIFT) & ETH_EQOS_MTL_TXQ_TQS_MASK;
        Eth_Mac_RegWrite(ETH_EQOS_REG_MTL_TXQ0_OP_MODE, txq);

        /* FEP and FUP stay clear so errored and undersized frames are dropped
         * in the MAC. EHFC stays clear because a single station with a small
         * ring gains nothing from pause frames and they complicate a bring-up
         * enormously - a link partner that honours pause looks like a link
         * that has hung. */
        rxq = ETH_EQOS_MTL_RXQ_RSF;
        rxq &= ~(ETH_EQOS_MTL_RXQ_FEP | ETH_EQOS_MTL_RXQ_FUP |
                 ETH_EQOS_MTL_RXQ_EHFC);
        rxq |= (Eth_Mac_QueueSizeField(
                    (feature1 & ETH_EQOS_HW_FEAT1_RXFIFO_MASK) >>
                        ETH_EQOS_HW_FEAT1_RXFIFO_SHIFT,
                    ETH_EQOS_MTL_RXQ_RQS_MASK >> ETH_EQOS_MTL_RXQ_RQS_SHIFT)
                << ETH_EQOS_MTL_RXQ_RQS_SHIFT) & ETH_EQOS_MTL_RXQ_RQS_MASK;
        Eth_Mac_RegWrite(ETH_EQOS_REG_MTL_RXQ0_OP_MODE, rxq);
    }

    return ret;
}

/**
 * \brief Program the DMA channel: rings, buffer size, bursts, tail pointers.
 *
 * \details
 * The ring length registers hold N minus one, not N. Writing N makes the DMA
 * run one descriptor past the end of the array on every lap, which corrupts
 * whatever the linker put next.
 */
static void Eth_Mac_ConfigureDma(void)
{
    uint32_t value;

    /* Fixed-length bursts and address-aligned beats. Both are safe because
     * every buffer and descriptor here starts on a 32-octet boundary, and
     * both cut the number of bus transactions per frame. */
    Eth_Mac_RegModify(ETH_EQOS_REG_DMA_SYSBUS_MODE,
                      0UL,
                      ETH_EQOS_DMA_SYSBUS_FB | ETH_EQOS_DMA_SYSBUS_AAL);

    /* DSL gives every descriptor a private cache line; see the file header. */
    value = (ETH_MAC_DESC_SKIP_WORDS << ETH_EQOS_DMA_CH_CTRL_DSL_SHIFT) &
            ETH_EQOS_DMA_CH_CTRL_DSL_MASK;
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_CONTROL, value);

    value = (ETH_MAC_DMA_PBL << ETH_EQOS_DMA_CH_TX_PBL_SHIFT) &
            ETH_EQOS_DMA_CH_TX_PBL_MASK;
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_TX_CONTROL, value);

    value = (ETH_MAC_DMA_PBL << ETH_EQOS_DMA_CH_RX_PBL_SHIFT) &
            ETH_EQOS_DMA_CH_RX_PBL_MASK;
    value |= ((uint32_t)ETH_CFG_BUFFER_SIZE <<
              ETH_EQOS_DMA_CH_RX_RBSZ_SHIFT) & ETH_EQOS_DMA_CH_RX_RBSZ_MASK;
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_RX_CONTROL, value);

    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_TXDESC_LIST,
                     Eth_Mac_DmaAddr(&Eth_MacTxDesc[0]));
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_RXDESC_LIST,
                     Eth_Mac_DmaAddr(&Eth_MacRxDesc[0]));

    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_TXDESC_RLEN,
                     ((uint32_t)ETH_CFG_TX_RING_LEN - 1UL) &
                         ETH_EQOS_DMA_CH_RING_LEN_MASK);
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_RXDESC_RLEN,
                     ((uint32_t)ETH_CFG_RX_RING_LEN - 1UL) &
                         ETH_EQOS_DMA_CH_RING_LEN_MASK);

    /* Nothing to send yet, so the transmit tail sits on the first descriptor,
     * which the engine reads as "stop here". */
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_TXDESC_TAIL, Eth_Mac_TxDescAddr(0UL));
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_RXDESC_TAIL,
                     Eth_Mac_RxTailSentinel());

    /* Channel interrupt sources; see ETH_MAC_DMA_CH0_IE for what is enabled
     * in which build and why. Clearing the status afterwards leaves no stale
     * cause behind, so a line that is asserted from here on was asserted by a
     * frame and not by whatever the block was doing before the reset. */
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_INT_ENABLE, ETH_MAC_DMA_CH0_IE);
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_STATUS,
                     ETH_EQOS_DMA_CH_STAT_CLEAR_ALL);
}

/**
 * \brief Set MAC_CONFIGURATION to its default, with the engines still off.
 *
 * \details
 * PS selects the 10/100 media interface. It must be set for MII and RMII;
 * left clear the MAC expects GMII and nothing is transmitted at all.
 *
 * ACS and CST are deliberately left clear, so the FCS is written into the
 * receive buffer and the reported length includes it. The alternative is to
 * let the MAC strip it, but the stripping rules differ between length-field
 * frames and type-field frames, so the length reported to the caller would
 * depend on the frame's contents. Subtracting four in software is uniform,
 * and it is why ETH_CFG_BUFFER_SIZE is required to hold ETH_FRAME_MAX plus
 * four.
 *
 * IPC stays clear: this stack computes and checks its own IP and ICMP
 * checksums, so hardware offload would only add a second, silent authority on
 * whether a frame is good.
 */
static void Eth_Mac_ConfigureMac(void)
{
    uint32_t value = ETH_EQOS_MAC_CONF_PS |
                     ETH_EQOS_MAC_CONF_FES |
                     ETH_EQOS_MAC_CONF_DM;

    Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_CONFIGURATION, value);

    /* Perfect filtering on address 0, broadcast accepted. Promiscuous and
     * receive-all are explicitly off; leaving them on makes every frame on
     * the segment consume a descriptor and hides real filtering faults. */
    Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_PACKET_FILTER, 0UL);

    /* No pause frames in either direction. */
    Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_Q0_TX_FLOW_CTRL, 0UL);
    Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_RX_FLOW_CTRL, 0UL);

    /* Receive queue 0 carries ordinary traffic. Leaving this at zero is a
     * uniquely frustrating fault: the MAC receives, the PHY reports link, and
     * not one frame ever reaches a descriptor. */
    Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_RXQ_CTRL0,
                     (ETH_EQOS_MAC_RXQ_ENABLE_DCB <<
                      ETH_EQOS_MAC_RXQ_CTRL0_Q0EN_SHIFT) &
                         ETH_EQOS_MAC_RXQ_CTRL0_Q0EN_MASK);

    /* Polled driver; no MAC-level interrupt sources. */
    Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_INTERRUPT_ENABLE, 0UL);
}

/* ====================================================================== */
/* Public interface                                                       */
/* ====================================================================== */

Eth_ReturnType Eth_Mac_Init(void)
{
    Eth_ReturnType ret;
    uint32_t csrHz;

    Eth_MacState = ETH_MAC_STATE_UNINIT;
    Eth_MacBase = Eth_Port_GetMacBase();

    csrHz = Eth_Port_GetCsrClockHz();
    Eth_MacMdioCr = (Eth_Mac_MdioClockRange(csrHz) <<
                     ETH_EQOS_MDIO_ADDR_CR_SHIFT) & ETH_EQOS_MDIO_ADDR_CR_MASK;

    Eth_MacAddress.octet[0] = (uint8_t)ETH_CFG_MAC_ADDR_0;
    Eth_MacAddress.octet[1] = (uint8_t)ETH_CFG_MAC_ADDR_1;
    Eth_MacAddress.octet[2] = (uint8_t)ETH_CFG_MAC_ADDR_2;
    Eth_MacAddress.octet[3] = (uint8_t)ETH_CFG_MAC_ADDR_3;
    Eth_MacAddress.octet[4] = (uint8_t)ETH_CFG_MAC_ADDR_4;
    Eth_MacAddress.octet[5] = (uint8_t)ETH_CFG_MAC_ADDR_5;

    Eth_MacStats.txFrames = 0UL;
    Eth_MacStats.rxFrames = 0UL;
    Eth_MacStats.txErrors = 0UL;
    Eth_MacStats.rxErrors = 0UL;
    Eth_MacStats.rxDropped = 0UL;
    Eth_MacStats.txTimeouts = 0UL;

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)
    /* A notification left over from before the restart would send the caller
     * looking for a frame in a ring that is about to be rebuilt. The
     * registered callback is deliberately not cleared: the application
     * installs it once, and a restart of the controller is not a reason to
     * silently unhook it. */
    Eth_MacRxEvent = false;
#endif

    /*
     * SWR resets the MAC, the MTL and the DMA and self-clears when the reset
     * has propagated through every clock domain of the block. It therefore
     * only clears if all of those clocks are running - in RMII that includes
     * the 50 MHz reference clock arriving on the REF_CLK pin. A board whose
     * oscillator is dead, or whose REF_CLK pad was never muxed, hangs here
     * and nowhere else, which makes this timeout the single most informative
     * error the driver can return.
     */
    Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_MODE, ETH_EQOS_DMA_MODE_SWR);
    ret = Eth_Mac_WaitClear(ETH_EQOS_REG_DMA_MODE, ETH_EQOS_DMA_MODE_SWR);

    if (ret == ETH_OK)
    {
        /* After the reset, not before: SWR clears the whole DMA block, so a
         * mode written earlier would be thrown away. See
         * ETH_EQOS_DMA_MODE_INTM_LEVEL for why the reset value is not left
         * alone. */
        Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_MODE, ETH_EQOS_DMA_MODE_INTM_LEVEL);

        ret = Eth_Mac_ConfigureMtl();
    }

    if (ret == ETH_OK)
    {
        Eth_Mac_ConfigureMac();
        Eth_Mac_RingsInit();
        Eth_Mac_ConfigureDma();

        /* MDIO and the address filter are usable from here on. */
        Eth_MacState = ETH_MAC_STATE_STOPPED;
        ret = Eth_Mac_SetMacAddress(&Eth_MacAddress);
    }

    return ret;
}

Eth_ReturnType Eth_Mac_Start(void)
{
    Eth_ReturnType ret;

    if (Eth_MacState != ETH_MAC_STATE_STOPPED)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        /* MAC before DMA: the transmit and receive paths must already be
         * accepting data when the engines start pulling descriptors, or the
         * first frame of a burst can be lost. */
        Eth_Mac_RegModify(ETH_EQOS_REG_MAC_CONFIGURATION,
                          0UL,
                          ETH_EQOS_MAC_CONF_TE | ETH_EQOS_MAC_CONF_RE);

        Eth_Mac_RegModify(ETH_EQOS_REG_DMA_CH0_RX_CONTROL,
                          0UL,
                          ETH_EQOS_DMA_CH_RX_SR);
        Eth_Mac_RegModify(ETH_EQOS_REG_DMA_CH0_TX_CONTROL,
                          0UL,
                          ETH_EQOS_DMA_CH_TX_ST);

        /* Kick the receive tail so the engine leaves its suspended state. */
        Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_RXDESC_TAIL,
                         Eth_Mac_RxTailSentinel());

        Eth_MacState = ETH_MAC_STATE_RUNNING;
        ret = ETH_OK;
    }

    return ret;
}

/* Reported unused by whole-program analysis: this application never brings the
 * MAC down. It is part of the published driver API declared in Eth_Mac_Eqos.h
 * and is the only correct way to quiesce the DMA, so it stays. Accepted
 * deviation, not dead code. */
/* cppcheck-suppress unusedFunction */
Eth_ReturnType Eth_Mac_Stop(void)
{
    Eth_ReturnType ret;
    uint32_t spin;

    if (Eth_MacState != ETH_MAC_STATE_RUNNING)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        /* Give frames already handed over a bounded chance to leave, so a
         * stop does not truncate one mid-transmission. */
        spin = ETH_CFG_HW_SPIN_LIMIT;
        Eth_Mac_ReclaimTx();
        while ((Eth_MacTxUsed > 0UL) && (spin > 0UL))
        {
            Eth_Mac_ReclaimTx();
            spin--;
        }

        if (Eth_MacTxUsed > 0UL)
        {
            ETH_MAC_STAT_INC(txTimeouts);
        }

        Eth_Mac_RegModify(ETH_EQOS_REG_DMA_CH0_TX_CONTROL,
                          ETH_EQOS_DMA_CH_TX_ST,
                          0UL);
        Eth_Mac_RegModify(ETH_EQOS_REG_DMA_CH0_RX_CONTROL,
                          ETH_EQOS_DMA_CH_RX_SR,
                          0UL);

        /* Wait, bounded, for both MAC paths to go idle before removing their
         * enables; disabling a path mid-frame leaves the MTL queue holding a
         * fragment that the next start would emit. */
        (void)Eth_Mac_WaitClear(ETH_EQOS_REG_MAC_DEBUG,
                                ETH_EQOS_MAC_DEBUG_TPESTS |
                                    ETH_EQOS_MAC_DEBUG_RPESTS);

        Eth_Mac_RegModify(ETH_EQOS_REG_MAC_CONFIGURATION,
                          ETH_EQOS_MAC_CONF_TE | ETH_EQOS_MAC_CONF_RE,
                          0UL);

        Eth_MacState = ETH_MAC_STATE_STOPPED;
        ret = ETH_OK;
    }

    return ret;
}

Eth_ReturnType Eth_Mac_SetMacAddress(const Eth_MacAddrType *addr)
{
    Eth_ReturnType ret;
    uint32_t low;
    uint32_t high;

    if (addr == NULL)
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_MacState == ETH_MAC_STATE_UNINIT)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        if (addr != &Eth_MacAddress)
        {
            Eth_Mac_CopyAddr(&Eth_MacAddress, addr);
        }

        /* Octet 0 goes on the wire first and is the least significant byte of
         * the low register; octet 5 is the high byte of the high register.
         * Reversing this produces a station that answers to nothing and whose
         * frames arrive with a scrambled source address. */
        low = (uint32_t)Eth_MacAddress.octet[0];
        low |= (uint32_t)Eth_MacAddress.octet[1] << 8;
        low |= (uint32_t)Eth_MacAddress.octet[2] << 16;
        low |= (uint32_t)Eth_MacAddress.octet[3] << 24;

        high = (uint32_t)Eth_MacAddress.octet[4];
        high |= (uint32_t)Eth_MacAddress.octet[5] << 8;
        high &= ETH_EQOS_MAC_ADDR_HI_MASK;

        /* Low first: the hardware latches the pair when the high word is
         * written, and AE in the high word is what arms the comparison. */
        Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_ADDRESS0_LOW, low);
        Eth_Mac_RegWrite(ETH_EQOS_REG_MAC_ADDRESS0_HIGH,
                         high | ETH_EQOS_MAC_ADDR_HI_AE);

        ret = ETH_OK;
    }

    return ret;
}

Eth_ReturnType Eth_Mac_SetLinkParams(Eth_SpeedType speed,
                                     Eth_DuplexType duplex)
{
    Eth_ReturnType ret;
    uint32_t setMask = 0UL;

    if ((speed == ETH_SPEED_UNKNOWN) || (duplex == ETH_DUPLEX_UNKNOWN))
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_MacState == ETH_MAC_STATE_UNINIT)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        if (speed == ETH_SPEED_100_MBPS)
        {
            setMask |= ETH_EQOS_MAC_CONF_FES;
        }

        if (duplex == ETH_DUPLEX_FULL)
        {
            setMask |= ETH_EQOS_MAC_CONF_DM;
        }

        Eth_Mac_RegModify(ETH_EQOS_REG_MAC_CONFIGURATION,
                          ETH_EQOS_MAC_CONF_FES | ETH_EQOS_MAC_CONF_DM,
                          setMask);
        ret = ETH_OK;
    }

    return ret;
}

Eth_ReturnType Eth_Mac_SetLoopback(Eth_MacLoopbackType mode)
{
    Eth_ReturnType ret;

    if (Eth_MacState == ETH_MAC_STATE_UNINIT)
    {
        ret = ETH_E_STATE;
    }
    else if (mode == ETH_LOOPBACK_MAC)
    {
        /* DM is forced on: the MAC only loops back in full duplex, and in
         * half duplex the looped frame collides with itself and is dropped
         * with no error reported anywhere. */
        Eth_Mac_RegModify(ETH_EQOS_REG_MAC_CONFIGURATION,
                          0UL,
                          ETH_EQOS_MAC_CONF_LM | ETH_EQOS_MAC_CONF_DM);
        ret = ETH_OK;
    }
    else if (mode == ETH_LOOPBACK_NONE)
    {
        /* DM is left as it is; the caller restores the real link parameters
         * with Eth_Mac_SetLinkParams(). */
        Eth_Mac_RegModify(ETH_EQOS_REG_MAC_CONFIGURATION,
                          ETH_EQOS_MAC_CONF_LM,
                          0UL);
        ret = ETH_OK;
    }
    else
    {
        ret = ETH_E_PARAM;
    }

    return ret;
}

Eth_ReturnType Eth_Mac_ProvideTxBuffer(Eth_BufferType *buf)
{
    Eth_ReturnType ret;
    uint32_t index;

    if (buf == NULL)
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_MacState == ETH_MAC_STATE_UNINIT)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        /* Free whatever the DMA finished with since the last call; without
         * this the ring fills up permanently after ETH_MAC_TX_USABLE frames. */
        Eth_Mac_ReclaimTx();

        index = Eth_MacTxWrite;

        if ((Eth_MacTxUsed >= ETH_MAC_TX_USABLE) ||
            Eth_MacTxLent[index] ||
            Eth_MacTxPending[index])
        {
            ret = ETH_E_NO_BUFFER;
        }
        else
        {
            Eth_MacTxLent[index] = true;
            Eth_MacTxUsed++;
            Eth_MacTxWrite =
                Eth_Mac_NextIndex(index, (uint32_t)ETH_CFG_TX_RING_LEN);

            buf->data = &Eth_MacTxBuf[index][0];
            buf->length = 0U;
            /* Capacity is the largest legal frame, not the buffer size, so a
             * caller that fills to capacity still produces a legal frame. */
            buf->capacity = (uint16_t)ETH_FRAME_MAX;

            ret = ETH_OK;
        }
    }

    return ret;
}

/**
 * \brief Find the transmit slot a lent buffer belongs to.
 *
 * \param[in]  data  Buffer address handed back by the caller.
 * \param[out] index Ring index of the matching slot.
 *
 * \return true when \p data identifies a slot that is currently lent.
 *
 * \details
 * Matching by address rather than trusting an index in the caller's structure
 * means a stale or fabricated Eth_BufferType is rejected instead of writing a
 * descriptor for a buffer the DMA already owns.
 */
static bool Eth_Mac_FindLentTx(const uint8_t *data, uint32_t *index)
{
    bool found = false;
    uint32_t i;

    for (i = 0UL; i < (uint32_t)ETH_CFG_TX_RING_LEN; i++)
    {
        if ((data == &Eth_MacTxBuf[i][0]) && Eth_MacTxLent[i])
        {
            *index = i;
            found = true;
        }
    }

    return found;
}

Eth_ReturnType Eth_Mac_Transmit(Eth_BufferType *buf, uint16_t length)
{
    Eth_ReturnType ret;
    Eth_EqosDescType *desc;
    uint32_t index = 0UL;
    uint32_t len32;

    if ((buf == NULL) || (buf->data == NULL) ||
        (length < (uint16_t)ETH_HDR_LEN))
    {
        ret = ETH_E_PARAM;
    }
    else if (length > (uint16_t)ETH_FRAME_MAX)
    {
        ret = ETH_E_TOO_LONG;
    }
    else if (Eth_MacState != ETH_MAC_STATE_RUNNING)
    {
        ret = ETH_E_STATE;
    }
    else if (!Eth_Mac_FindLentTx(buf->data, &index))
    {
        ret = ETH_E_PARAM;
    }
    else
    {
        len32 = (uint32_t)length;
        desc = &Eth_MacTxDesc[index];

        /*
         * Clean the whole buffer, not just the frame. The buffer starts on a
         * cache-line boundary and is a whole number of lines long, so cleaning
         * all of it needs no rounding logic in the port and can never leave a
         * partially written line behind. Cleaning is the right direction here:
         * the core wrote the frame and the DMA is about to read it.
         */
        Eth_Port_CacheFlush(&Eth_MacTxBuf[index][0],
                            (uint32_t)ETH_CFG_BUFFER_SIZE);

        desc->des0 = Eth_Mac_DmaAddr(&Eth_MacTxBuf[index][0]);
        desc->des1 = 0UL;

        /* B1L is the length of this buffer; IOC makes the DMA raise TI when
         * the frame completes, which is what a debugger watches for. */
        desc->des2 = (len32 & ETH_EQOS_TDES2_B1L_MASK) | ETH_EQOS_TDES2_IOC;

        /* Ownership must not be handed over until des0 to des2 are in memory. */
        ETH_MAC_BARRIER();

        /* One buffer holds the whole frame, so this descriptor is both the
         * first and the last. FL equals B1L for the same reason. CIC is left
         * at zero: no checksum insertion, the stack does its own. */
        desc->des3 = ETH_EQOS_TDES3_OWN |
                     ETH_EQOS_TDES3_FD |
                     ETH_EQOS_TDES3_LD |
                     ((0UL << ETH_EQOS_TDES3_CIC_SHIFT) &
                      ETH_EQOS_TDES3_CIC_MASK) |
                     (len32 & ETH_EQOS_TDES3_FL_MASK);

        Eth_Port_CacheFlush(desc, (uint32_t)sizeof(Eth_EqosDescType));
        ETH_MAC_BARRIER();

        Eth_MacTxLent[index] = false;
        Eth_MacTxPending[index] = true;

        /*
         * The tail pointer names the first descriptor the DMA must NOT touch,
         * so it points at the next slot to be filled. Because one slot is
         * always kept free, that address is never a descriptor the engine is
         * still working on.
         */
        Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_TXDESC_TAIL,
                         Eth_Mac_TxDescAddr(Eth_MacTxWrite));

        buf->data = NULL;
        buf->length = 0U;
        buf->capacity = 0U;

        ret = ETH_OK;
    }

    return ret;
}

/**
 * \brief Decide whether a completed receive descriptor carries a usable frame.
 *
 * \param[in]  status    RDES3 as written back by the DMA.
 * \param[out] payloadLen Frame length with the FCS removed, valid only when
 *                        the function returns true.
 *
 * \return true when the descriptor holds one complete, error-free frame.
 *
 * \details
 * Three separate rejections, kept apart because they mean different things on
 * a bring-up:
 *   - FD and LD not both set: the frame spanned several buffers. With a
 *     1536-octet buffer that cannot happen for a legal frame, so it means the
 *     buffer size in the DMA does not match the one the ring was built with;
 *   - ES set: the MAC found a CRC, length, dribble or overflow error, which
 *     points at the PHY, the cable or the reference clock;
 *   - a length outside the legal range: nothing the wire can legitimately
 *     produce, so the descriptor itself is suspect.
 */
static bool Eth_Mac_RxFrameUsable(uint32_t status, uint32_t *payloadLen)
{
    bool usable = false;
    const uint32_t both = ETH_EQOS_RDES3_FD | ETH_EQOS_RDES3_LD;
    uint32_t packetLen = status & ETH_EQOS_RDES3_PL_MASK;

    if (((status & both) == both) && ((status & ETH_EQOS_RDES3_ES) == 0UL))
    {
        if ((packetLen >= ((uint32_t)ETH_HDR_LEN + ETH_MAC_FCS_LEN)) &&
            (packetLen <= (uint32_t)ETH_CFG_BUFFER_SIZE))
        {
            /* ACS and CST are off, so the FCS is in the buffer and counted in
             * PL. The caller is given the frame without it. */
            *payloadLen = packetLen - ETH_MAC_FCS_LEN;
            usable = true;
        }
    }

    return usable;
}

Eth_ReturnType Eth_Mac_Receive(Eth_BufferType *buf)
{
    Eth_ReturnType ret;
    /* Const because this path only ever reads the descriptor: re-arming goes
     * through Eth_Mac_RxDescArm, which owns every write. The words stay
     * volatile, so the DMA's updates are still re-read on every access. */
    const Eth_EqosDescType *desc;
    uint32_t index;
    uint32_t status;
    uint32_t payloadLen = 0UL;
    uint32_t attempts = 0UL;
    bool done = false;
    bool rearmed = false;

    if (buf == NULL)
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_MacState != ETH_MAC_STATE_RUNNING)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        ret = ETH_E_NO_DATA;
        Eth_Mac_RxCheckOverflow();

        /*
         * At most one lap of the ring. Errored frames are recycled and the
         * scan continues, so a burst of bad frames does not hide a good one
         * behind it, but the loop still has to terminate.
         */
        while ((!done) && (attempts < (uint32_t)ETH_CFG_RX_RING_LEN))
        {
            attempts++;
            index = Eth_MacRxRead;
            desc = &Eth_MacRxDesc[index];

            if (Eth_MacRxLent[index])
            {
                /*
                 * The ring has starved: this descriptor is still out with the
                 * caller, so its contents cannot be examined again without
                 * delivering the same frame twice. Nothing more can be done
                 * until the caller releases something.
                 */
                done = true;
            }
            else
            {
                /* The DMA wrote this descriptor, so any cached copy the core
                 * holds is stale and must be discarded before it is read. */
                Eth_Port_CacheInvalidate(desc,
                                         (uint32_t)sizeof(Eth_EqosDescType));
                status = desc->des3;

                if ((status & ETH_EQOS_RDES3_OWN) != 0UL)
                {
                    /* Still armed and unwritten: no frame here, and none
                     * behind it either, because the DMA fills in order. */
                    done = true;
                }
                else
                {
                    Eth_MacRxRead = Eth_Mac_NextIndex(
                        index, (uint32_t)ETH_CFG_RX_RING_LEN);

                    if (Eth_Mac_RxFrameUsable(status, &payloadLen))
                    {
                        /* Invalidate the buffer before reading the frame out
                         * of it, for the same reason as the descriptor. The
                         * whole buffer is invalidated so the port needs no
                         * rounding: it is line aligned and line sized. */
                        Eth_Port_CacheInvalidate(
                            &Eth_MacRxBuf[index][0],
                            (uint32_t)ETH_CFG_BUFFER_SIZE);

                        Eth_MacRxLent[index] = true;
                        buf->data = &Eth_MacRxBuf[index][0];
                        buf->length = (uint16_t)payloadLen;
                        buf->capacity = (uint16_t)ETH_CFG_BUFFER_SIZE;

                        ETH_MAC_STAT_INC(rxFrames);
                        ret = ETH_OK;
                        done = true;
                    }
                    else
                    {
                        if ((status & ETH_EQOS_RDES3_ES) != 0UL)
                        {
                            ETH_MAC_STAT_INC(rxErrors);
                        }
                        else
                        {
                            ETH_MAC_STAT_INC(rxDropped);
                        }

                        /* Unusable, so it goes straight back to the DMA. */
                        Eth_Mac_RxDescArm(index);
                        rearmed = true;
                    }
                }
            }
        }

        if (rearmed)
        {
            Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_RXDESC_TAIL,
                             Eth_Mac_RxTailSentinel());
        }
    }

    return ret;
}

Eth_ReturnType Eth_Mac_ReleaseRxBuffer(Eth_BufferType *buf)
{
    Eth_ReturnType ret;
    uint32_t index = 0UL;
    bool found = false;
    uint32_t i;

    if ((buf == NULL) || (buf->data == NULL))
    {
        ret = ETH_E_PARAM;
    }
    else if (Eth_MacState == ETH_MAC_STATE_UNINIT)
    {
        ret = ETH_E_STATE;
    }
    else
    {
        for (i = 0UL; i < (uint32_t)ETH_CFG_RX_RING_LEN; i++)
        {
            if ((buf->data == &Eth_MacRxBuf[i][0]) && Eth_MacRxLent[i])
            {
                index = i;
                found = true;
            }
        }

        if (!found)
        {
            ret = ETH_E_PARAM;
        }
        else
        {
            Eth_MacRxLent[index] = false;
            Eth_Mac_RxDescArm(index);

            /* Rewriting the tail pointer restarts a receive engine that had
             * suspended for want of descriptors. */
            Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_RXDESC_TAIL,
                             Eth_Mac_RxTailSentinel());

            buf->data = NULL;
            buf->length = 0U;
            buf->capacity = 0U;

            ret = ETH_OK;
        }
    }

    return ret;
}

const Eth_MacStatsType *Eth_Mac_GetStats(void)
{
    return &Eth_MacStats;
}

/* ====================================================================== */
/* Receive interrupt                                                      */
/*                                                                        */
/* Present only when ETH_CFG_ENABLE_RX_INTERRUPT is set. The concurrency  */
/* contract these three functions implement is written out in full in the */
/* file description of Eth_Mac_Eqos.h; the short version is that the      */
/* handler owns nothing but DMA_CH0_STATUS and one flag, and that every   */
/* other function in this driver stays the property of the single         */
/* main-loop context.                                                     */
/* ====================================================================== */

#if (ETH_CFG_ENABLE_RX_INTERRUPT != 0)

void Eth_Mac_RxIrqHandler(void)
{
    uint32_t status;
    uint32_t clear;
    Eth_MacRxNotifyFn notify;

    /*
     * Nothing may be read or written before Eth_Mac_Init() has latched the
     * register base: the address is simply not known, and a register access
     * through a base of zero is a wild write. No interrupt can actually be
     * pending in that window, because the source is enabled by the same
     * function that sets the base, but a handler wired into a vector table is
     * reachable by a spurious or misrouted interrupt at any time, and the
     * cost of the check is one compare.
     */
    if (Eth_MacBase != 0UL)
    {
        status = Eth_Mac_RegRead(ETH_EQOS_REG_DMA_CH0_STATUS);
        clear = status & ETH_MAC_RX_IRQ_ACK_MASK;

        /* Accumulated, never sampled. RBU and the bus-error bits are set for
         * one interrupt and cleared by the very next write, so a debugger
         * reading the live register will essentially never catch one; the
         * running OR is the only way to learn afterwards that the ring
         * overflowed at some point during a flood. */
        ETH_MAC_STAT_OR(rxIrqStatusSeen, status);

        if (clear != 0UL)
        {
            ETH_MAC_STAT_INC(rxIrqCount);
        }
        else
        {
            ETH_MAC_STAT_INC(rxIrqSpurious);
        }

        if (clear != 0UL)
        {
            /*
             * Acknowledge by writing back only the bits that were read as
             * set. The register is write-one-to-clear, so this clears exactly
             * those causes: a bit the DMA raises between the read and this
             * write is left standing and raises the line again, rather than
             * being cleared without ever having been seen.
             *
             * Both bits are written, but NOT for the reason an earlier
             * version of this comment claimed. It asserted that NIS is the
             * summary that drives the line, so that clearing RI alone would
             * leave the vector re-entering for ever. That is false for the
             * vector this driver actually uses.
             *
             * IRQ 107 is the PER-CHANNEL receive line, not the common one.
             * Whatever DMA_MODE.INTM is set to, that line is governed by RI
             * alone: in mode 0 it is a pulse, and in modes 1 and 2 it is a
             * level de-asserted when software clears RI. NIS never holds it
             * up.
             *
             * NIS is still written, because clearing a write-one-to-clear
             * status bit that was read as set is free and leaves the summary
             * consistent for anyone who later enables the common vector. It
             * is a deliberate superset, not a necessity - which matters,
             * because the next person to read this should not conclude that
             * some other line depends on it.
             */
            Eth_Mac_RegWrite(ETH_EQOS_REG_DMA_CH0_STATUS, clear);
        }

        /*
         * Recorded on every entry, including one that found no status bit
         * set. That is not a defensive flourish: Eth_Mac_RxCheckOverflow()
         * clears RI from the main loop, so an entry that arrives just after a
         * drain legitimately finds nothing to acknowledge - and the frame
         * whose RI was cleared that way must still be announced, or it sits
         * in its descriptor until something else calls Eth_Mac_Receive(). The
         * cost of being wrong in this direction is one scan of an empty ring.
         */
        Eth_MacRxEvent = true;

        /* Read once into a local: the pointer is volatile because task
         * context may replace it, and testing one copy while calling another
         * is exactly how a NULL check gets skipped. */
        notify = Eth_MacRxNotify;
        if (notify != NULL)
        {
            notify();
        }
    }
}

bool Eth_Mac_ConsumeRxEvent(void)
{
    bool pending = Eth_MacRxEvent;

    if (pending)
    {
        /* Cleared only when it was set, so this can never discard an event
         * the caller was not told about. See the header for why the read and
         * the clear do not have to be atomic against the handler. */
        Eth_MacRxEvent = false;
    }

    return pending;
}

bool Eth_Mac_RxEventPending(void)
{
    return Eth_MacRxEvent;
}

/* cppcheck-suppress unusedFunction ; published driver API. This application
 * drains the ring from the main loop and needs no callback, but a caller
 * integrating an RTOS uses this to post a semaphore from the handler. Kept
 * deliberately - removing it would make that integration edit the driver. */
void Eth_Mac_SetRxNotification(Eth_MacRxNotifyFn notify)
{
    /* One aligned pointer store, which the core cannot tear, so the handler
     * sees either the old value or the new one and never a mixture. */
    Eth_MacRxNotify = notify;
}

#endif /* ETH_CFG_ENABLE_RX_INTERRUPT */

/** \} */ /* end of group eth_mac_eqos */
