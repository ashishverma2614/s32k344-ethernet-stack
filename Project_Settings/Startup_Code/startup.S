/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/*
 * startup.S - reset entry for S32K344, with explicit SRAM ECC initialisation
 *
 * Written in assembly rather than C for one specific reason: S32K3 SRAM is
 * ECC-protected, and reading a location that has never been written raises
 * an ECC error. The stack lives in SRAM, so the initialisation loop cannot
 * itself use the stack - which a C function gives no way to guarantee. Here
 * the loop is register-only by construction, and the stack pointer is not
 * set up until after SRAM has been written.
 *
 * ECC on this part is computed over 64-bit granules, so the fill uses STRD
 * on an 8-byte-aligned region. The linker script aligns __SRAM_START and
 * __SRAM_END to 8 for exactly this reason.
 */

    .syntax unified
    .cpu    cortex-m7
    .thumb

/* ---------------------------------------------------------------------- */
/* Vector table                                                            */
/* ---------------------------------------------------------------------- */
    .section .vectors, "a"
    .align 2
    .globl  __Vectors
__Vectors:
    .word   __StackTop              /* 0  Initial SP                       */
    .word   Reset_Handler           /* 1  Reset                            */
    .word   Default_Handler         /* 2  NMI                              */
    .word   HardFault_Handler       /* 3  HardFault                        */
    .word   Default_Handler         /* 4  MemManage                        */
    .word   Default_Handler         /* 5  BusFault                         */
    .word   Default_Handler         /* 6  UsageFault                       */
    .word   0                       /* 7  reserved                         */
    .word   0                       /* 8  reserved                         */
    .word   0                       /* 9  reserved                         */
    .word   0                       /* 10 reserved                         */
    .word   Default_Handler         /* 11 SVCall                           */
    .word   Default_Handler         /* 12 DebugMonitor                     */
    .word   0                       /* 13 reserved                         */
    .word   Default_Handler         /* 14 PendSV                           */
    .word   SysTick_Handler         /* 15 SysTick                          */

    /* Device interrupts.
     *
     * Two entries are named; the rest park in Default_Handler, where a
     * spurious interrupt sits in a loop the debugger can see rather than
     * running off into unmapped memory.
     *
     * The named pair are declared weak and aliased to Default_Handler at the
     * end of this file, so a build that defines neither still links and
     * still behaves exactly as the flat table did. A C definition of either
     * name overrides the alias at link time - which is how the Ethernet
     * stack installs its handlers without this file knowing anything about
     * it. */
    .rept   107                     /* IRQ 0 .. 106                        */
    .word   Default_Handler
    .endr
    .word   ENET_2_Handler          /* IRQ 107  EMAC receive               */
    .rept   132                     /* IRQ 108 .. 239                      */
    .word   Default_Handler
    .endr

/* ---------------------------------------------------------------------- */
/* Reset                                                                   */
/* ---------------------------------------------------------------------- */
    .text
    .thumb_func
    .align 2
    .globl  Reset_Handler
    .type   Reset_Handler, %function
Reset_Handler:
    cpsid   i                       /* no interrupts until RAM is sane     */

    /* --- 1. ECC-initialise the whole SRAM block ---------------------------
     * Register-only. No stack, no memory reads - only 64-bit writes.
     */
    ldr     r0, =__SRAM_START
    ldr     r1, =__SRAM_END
    movs    r2, #0
    movs    r3, #0
1:
    cmp     r0, r1
    bhs     2f
    strd    r2, r3, [r0], #8
    b       1b
2:

    /* --- 2. Stack pointer -------------------------------------------------
     * Safe now: the region it points into has been written.
     */
    ldr     r0, =__StackTop
    mov     sp, r0

    /* --- 3. Copy .data from flash to SRAM -------------------------------- */
    ldr     r0, =__etext
    ldr     r1, =__data_start__
    ldr     r2, =__data_end__
3:
    cmp     r1, r2
    bhs     4f
    ldr     r3, [r0], #4
    str     r3, [r1], #4
    b       3b
4:

    /* --- 4. Zero .bss ----------------------------------------------------
     * Already written by the ECC pass above, so this is about C semantics,
     * not ECC.
     */
    ldr     r0, =__bss_start__
    ldr     r1, =__bss_end__
    movs    r2, #0
5:
    cmp     r0, r1
    bhs     6f
    str     r2, [r0], #4
    b       5b
6:

    /* --- 5. Core setup ---------------------------------------------------
     * VTOR must point at our table: the BAF may leave it elsewhere.
     */
    ldr     r0, =0xE000ED08         /* SCB->VTOR                           */
    ldr     r1, =__Vectors
    str     r1, [r0]

    /* Enable CP10/CP11 so the FPU is usable. GCC is invoked with a
     * hard-float ABI for Cortex-M7, so this must happen before any C code
     * that touches floating point - otherwise it faults. */
    ldr     r0, =0xE000ED88         /* SCB->CPACR                          */
    ldr     r1, [r0]
    orr     r1, r1, #(0xF << 20)
    str     r1, [r0]
    dsb
    isb

    cpsie   i

    bl      main

    /* main() should not return. If it does, park somewhere visible. */
7:
    b       7b
    .size   Reset_Handler, . - Reset_Handler

/* ---------------------------------------------------------------------- */
/* Fault / default handlers                                                */
/* ---------------------------------------------------------------------- */
    .thumb_func
    .align 2
/* Weak aliases for the two named vectors above. A translation unit that
 * defines either symbol replaces the alias at link time; one that does not
 * leaves it pointing here, so this file is correct either way and needs no
 * configuration macro of its own. .thumb_set is required rather than .set:
 * the symbol must carry the Thumb bit, and a plain .set would install an
 * even address that faults the moment the vector is taken. */
    .weak   SysTick_Handler
    .thumb_set SysTick_Handler, Default_Handler
    .weak   ENET_2_Handler
    .thumb_set ENET_2_Handler, Default_Handler

    .globl  Default_Handler
    .type   Default_Handler, %function
Default_Handler:
    b       .
    .size   Default_Handler, . - Default_Handler

    .thumb_func
    .align 2
    .globl  HardFault_Handler
    .type   HardFault_Handler, %function
HardFault_Handler:
    b       .
    .size   HardFault_Handler, . - HardFault_Handler

    .end
