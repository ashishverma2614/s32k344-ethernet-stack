/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ashish kumar Verma
 */

/*
 * boot_header.c - S32K344 Image Vector Table
 *
 * The BAF (boot assist firmware) reads this structure out of data flash at
 * 0x10000000 and uses it to decide which core to start and where. Without a
 * valid header the part does not run the application at all - it is not
 * optional, and its absence looks exactly like "the code never ran".
 *
 * Layout and marker are the image vector table format the boot assist
 * firmware requires (S32K3xx reference manual, boot chapter), reduced to the
 * single-core case: the S32K344 is a lockstep pair presenting one CM7, so
 * only CM7_0 has a start address.
 */

#include <stdint.h>

/* Defined by the linker script as the address of the vector table. */
extern const uint32_t CM7_0_START_ADDRESS;

typedef const struct
{
    const uint32_t  Header;
    const uint32_t  BootConfig;
    const uint32_t  Reserved3;
    const uint32_t *CM7_0_StartAddress;
    const uint32_t  Reserved4;
    const uint32_t *CM7_1_StartAddress;
    const uint32_t  Reserved5;
    const uint32_t *CM7_2_StartAddress;
    const uint32_t *XRDCConfig_StartAddress;
    const uint32_t *LCConfig;
    const uint32_t  Reserved1;
    const uint32_t *HseFwHeader_StartAddress;
    const uint8_t   Reserved[192];
    const uint8_t   CMAC[16];
} boot_header_t;

typedef struct
{
    uint32_t Header;
    uint32_t MDAConfig_ProcessorCore0;
    uint32_t MDAConfig_eDMA_AHB;
    uint32_t MDAConfig_TestPort_AHB;
    uint32_t MDAConfig_ProcessorCore1;
    uint32_t MDAConfig_ENET_AHB;
    uint32_t Reserved0[10];
    uint32_t PDAC[14][2];
    uint32_t Reserved2[20];
    uint8_t  CMAC[16];
} xrdc_config_t;

/* 0xFFFFFFFF in the header word means "no configuration supplied", which
 * leaves the reset defaults in place. That is what we want here - locking
 * down access control is not this program's job. */
const uint32_t      lc_config  = 0xFFFFFFFFu;
const xrdc_config_t xrdc_config = { .Header = 0xFFFFFFFFu };

const boot_header_t __attribute__((section(".boot_header"), used)) boot_header =
{
    .Header                   = 0x5AA55AA5u,   /* IVT magic               */
    .BootConfig               = 1u,            /* booting core is CM7_0   */
    .CM7_0_StartAddress       = &CM7_0_START_ADDRESS,
    .XRDCConfig_StartAddress  = (const uint32_t *)&xrdc_config,
    .LCConfig                 = (const uint32_t *)&lc_config,
    .HseFwHeader_StartAddress = (const uint32_t *)0u,
};
