#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
# =====================================================================
# build_host.sh - Tier 4: the protocol self tests on the PC
#
#   ./host/build_host.sh          build and run
#   ./host/build_host.sh -v       echo the command lines
#   HOST_CC=/path/gcc ./host/build_host.sh
#
# Compiles eth/net/*.c unchanged, with host/ standing in for the MAC and
# the port, using the MinGW gcc on this machine, and runs the result.
# Exit status is the number of failing suites. The same warning flags as
# the target build: a warning here is a warning there.
# =====================================================================
set -e
set -u

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"

CC=${HOST_CC:-/c/MinGW/bin/gcc}
# HOST_CC may be a path (the Windows default) or a name on PATH ("gcc").
if [ ! -x "$CC" ] && ! command -v "$CC" >/dev/null 2>&1; then
    echo "build_host.sh: no host compiler at $CC (set HOST_CC)" >&2
    exit 2
fi

VERBOSE=0
[ "${1:-}" = "-v" ] && VERBOSE=1

OUT=host/build
mkdir -p "$OUT"

# HOST_CFLAGS adds to these; on a 64-bit Linux host pass -m32 so that int,
# long and pointers are 32 bits wide, as they are on the Cortex-M7.
CFLAGS="-std=c11 -Wall -Wextra -Wconversion -Wshadow -O1 -g -DETH_HOST_BUILD=1 ${HOST_CFLAGS:-}"
INCLUDES="-I eth/inc -I eth/cfg -I eth/net -I eth/mac_eqos -I eth/phy"
SOURCES="eth/net/Eth_Net.c eth/net/Eth_Ipv4.c eth/net/Eth_Arp.c eth/net/Eth_Icmp.c \
eth/net/Eth_Udp.c eth/net/Eth_Tcp.c eth/net/Eth_Dhcp.c \
host/Eth_Port_Host.c host/Eth_Mac_Host.c host/host_main.c"

cmd="$CC $CFLAGS $INCLUDES $SOURCES -o $OUT/selftest.exe"
[ $VERBOSE -eq 1 ] && echo "$cmd"
$cmd
echo "built $OUT/selftest.exe"
"$OUT/selftest.exe"
