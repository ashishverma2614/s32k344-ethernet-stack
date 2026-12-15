/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/*
 * S32K344_flash.ld - minimal flash link for FRDM-A-S32K344
 *
 * Memory map confirmed for S32K344EHT1MPBST (the part fitted at U2):
 *   4 MB program flash, 512 KB RAM total, from the S32K3xx part-number
 *   dashboard embedded in the S32K3xx data sheet rev 14.
 *
 * Region origins and lengths are the S32K344 memory map. The BAF region at
 * 0x007F4000 pins the top of program flash, and SRAM follows immediately
 * after the 32 KB standby block.
 *
 * Deliberately simple: everything lives in PFLASH and SRAM. ITCM and DTCM
 * are declared but unused, so their ECC never has to be initialised.
 */

__STACK_SIZE = 0x00004000;   /* 16 KB: TCP segment in, DATA callback, echo Send, Output, Emit nest two segment-sized locals */

MEMORY
{
  ITCM        (RWX) : ORIGIN = 0x00000000, LENGTH = 0x10000
  PFLASH       (RX) : ORIGIN = 0x00400000, LENGTH = 0x3F4000
  DFLASH       (RX) : ORIGIN = 0x10000000, LENGTH = 0x20000
  DTCM         (RW) : ORIGIN = 0x20000000, LENGTH = 0x20000
  SRAM_STDBY   (RW) : ORIGIN = 0x20400000, LENGTH = 0x8000
  SRAM         (RW) : ORIGIN = 0x20408000, LENGTH = 0x48000
}

ENTRY(Reset_Handler)

SECTIONS
{
  .text :
  {
    KEEP(*(.vectors))
    *(.text*)
    *(.rodata*)
    . = ALIGN(8);
  } > PFLASH

  __etext = ALIGN(8);

  /* The BAF reads this to find the application. It lives at the start of
   * data flash, 0x10000000, where the BAF looks for it. */
  .boot_header :
  {
    KEEP(*(.boot_header))
  } > DFLASH

  .data : AT (__etext)
  {
    . = ALIGN(8);
    __data_start__ = .;
    *(.data*)
    . = ALIGN(8);
    __data_end__ = .;
  } > SRAM

  .bss (NOLOAD) :
  {
    . = ALIGN(8);
    __bss_start__ = .;
    *(.bss*)
    *(COMMON)
    . = ALIGN(8);
    __bss_end__ = .;
  } > SRAM

  .stack (NOLOAD) :
  {
    . = ALIGN(8);
    __StackLimit = .;
    . += __STACK_SIZE;
    . = ALIGN(8);
    __StackTop = .;
  } > SRAM

  PROVIDE(__stack = __StackTop);

  /* Whole-region bounds for the ECC initialisation loop in startup.S. The
   * entire SRAM block is written before anything reads it, which covers
   * .data, .bss and the stack in one pass without needing to know where
   * each one starts. */
  __SRAM_START = ORIGIN(SRAM);
  __SRAM_END   = ORIGIN(SRAM) + LENGTH(SRAM);

  /* The boot header points the core here. */
  __VECTOR_TABLE = ADDR(.text);
  PROVIDE(CM7_0_START_ADDRESS = __VECTOR_TABLE);

  ASSERT(__StackTop <= ORIGIN(SRAM) + LENGTH(SRAM), "SRAM overflow")
}
