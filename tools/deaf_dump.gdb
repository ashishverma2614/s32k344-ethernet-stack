# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
# Attach through the P&E server, let the board run until gdb_halt_on_deaf.py
# breaks in (the board stopped answering, or the time ran out), then print
# everything that says why. No load: the flashed image is the current build.
set pagination off
set confirm off
target remote :7224
monitor reset
continue

echo \n=== HALTED: where the CPU is ===\n
info registers
p/x $primask
p/x $basepri
p/x $faultmask
bt
echo \n=== fault status: CFSR HFSR DFSR MMFAR BFAR AFSR ===\n
x/6xw 0xE000ED28
echo \n=== NVIC ISER3 / ISPR3 / IABR3 (bit 11 = EMAC_2, IRQ 107) ===\n
x/1xw 0xE000E10C
x/1xw 0xE000E20C
x/1xw 0xE000E30C

echo \n=== application ===\n
p App_Diag.pass
p App_Diag.timeMs
p App_Diag.idleWakeups
p App_Diag.status
p App_Diag.lastPollResult
p App_Diag.link
p App_Diag.stats
p App_Diag.netStats

echo \n=== interface ===\n
p Eth_If_State
p Eth_If_Link
p Eth_If_PollCount

echo \n=== MAC driver ===\n
p Eth_MacState
p Eth_MacStats
p Eth_MacRxEvent
p Eth_MacRxRead
p Eth_MacRxLent
p Eth_MacTxUsed
p Eth_MacTxRead
p Eth_MacTxPending
p/x Eth_MacBase
echo DMA_CH0_STATUS DMA_CH0_CONTROL TX_CONTROL RX_CONTROL:\n
x/1xw Eth_MacBase+0x1160
x/1xw Eth_MacBase+0x1100
x/1xw Eth_MacBase+0x1104
x/1xw Eth_MacBase+0x1108
echo DMA_CH0_INTERRUPT_ENABLE, CURRENT_APP_TXDESC, CURRENT_APP_RXDESC, RXDESC_TAIL:\n
x/1xw Eth_MacBase+0x1134
x/1xw Eth_MacBase+0x1144
x/1xw Eth_MacBase+0x114C
x/1xw Eth_MacBase+0x1128
echo DMA_DEBUG_STATUS0, MAC_CONFIGURATION, MAC_DEBUG, MTL_TXQ0_DEBUG, MTL_RXQ0_DEBUG:\n
x/1xw Eth_MacBase+0x100C
x/1xw Eth_MacBase+0x0000
x/1xw Eth_MacBase+0x0114
x/1xw Eth_MacBase+0x0D08
x/1xw Eth_MacBase+0x0D38
echo MMC rx fifo overflow / rx crc error counters:\n
x/1xw Eth_MacBase+0x0794
x/1xw Eth_MacBase+0x07D4

echo \n=== TCP ===\n
p Eth_TcpStats
p Eth_Tcp_Conns[0]
p Eth_Tcp_Conns[1]

echo \n=== HTTP ===\n
p App_Http_Stats
p App_Http_Conns

echo \n=== DHCP ===\n
p Eth_Dhcp_FallbackActive
p Eth_Dhcp_LinkWasUp

echo \n=== control port reply buffer (first 200) ===\n
p ((char*)App_CtrlReply)[0]@200
echo \n=== stack pointer and main-loop return address sanity ===\n
p/x $sp
info symbol $pc
detach
quit
