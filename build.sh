#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
# =====================================================================
# build.sh - build the firmware from a terminal, without the IDE
#
# The S32 Design Studio project (.project/.cproject) is one way to build;
# this script is the other, and it is the one every hardware test in
# doc/TEST_PLAN.md ran on. It exists so that:
#   - a build can run from a terminal, a hook or CI;
#   - the exact command line applied to every file is visible;
#   - a broken build can be blamed on the code rather than on the IDE.
#
# It uses the GNU Arm compiler that ships inside S32DS 3.6.10 by default.
# Any arm-none-eabi-gcc 11 or later works: point GCC_DIR at its bin folder.
#
# Every file compiled here belongs to this project: the startup code, the
# boot header and the linker script in Project_Settings/, the register
# map in include/, the stack in eth/ and the application in src/. Nothing
# is taken from a vendor SDK.
#
# USAGE
#   ./build.sh                build (default)
#   ./build.sh clean          remove the output directory
#   ./build.sh flash          build, then program the board through a
#                             P&E probe (no IDE, no debug session)
#   ./build.sh -v             echo every command line
#   GCC_DIR=/path ./build.sh  use a different toolchain bin directory
#   EXTRA_CFLAGS="-DETH_CFG_ENABLE_TCP=0" ./build.sh
#                             override Eth_Cfg.h defaults
#   PE_INTERFACE=OPENSDA ./build.sh flash
#                             on-board debugger instead of a Multilink
#
# OUTPUT
#   build/Ethernet_FRDM_S32k344_Learning.elf   for the debugger
#   build/Ethernet_FRDM_S32k344_Learning.hex   for flash programmers
#   build/Ethernet_FRDM_S32k344_Learning.map   where everything landed
#
# EXIT STATUS
#   0 on success. The script runs under "set -e", so the first failing
#   compile or link stops it before stale objects can be linked.
# =====================================================================
set -e
set -u

# Every path below is relative to the project root. That matters on
# Windows: the compiler is a native executable and does not understand
# MSYS "/c/..." paths, but it handles relative ones fine.
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$ROOT"

# ---------------------------------------------------------------------
# Toolchain
# ---------------------------------------------------------------------
GCC_DIR=${GCC_DIR:-/c/NXP/S32DS.3.6.10/S32DS/build_tools/gcc_v11.4/gcc-11.4-arm32-eabi/bin}

if [ -x "$GCC_DIR/arm-none-eabi-gcc-11.4.0.exe" ]; then
    CC="$GCC_DIR/arm-none-eabi-gcc-11.4.0.exe"
elif [ -x "$GCC_DIR/arm-none-eabi-gcc.exe" ]; then
    CC="$GCC_DIR/arm-none-eabi-gcc.exe"
elif [ -x "$GCC_DIR/arm-none-eabi-gcc" ]; then
    CC="$GCC_DIR/arm-none-eabi-gcc"
elif command -v arm-none-eabi-gcc >/dev/null 2>&1; then
    CC=arm-none-eabi-gcc
else
    echo "build.sh: no arm-none-eabi-gcc found; set GCC_DIR." >&2
    exit 1
fi
TOOL_PREFIX=$(dirname -- "$CC")/arm-none-eabi-
[ "$CC" = arm-none-eabi-gcc ] && TOOL_PREFIX=arm-none-eabi-
SIZE=""
OBJCOPY=""
for ext in .exe ""; do
    [ -z "$SIZE" ]    && command -v "${TOOL_PREFIX}size$ext"    >/dev/null 2>&1 && SIZE="${TOOL_PREFIX}size$ext"
    [ -z "$OBJCOPY" ] && command -v "${TOOL_PREFIX}objcopy$ext" >/dev/null 2>&1 && OBJCOPY="${TOOL_PREFIX}objcopy$ext"
done

# ---------------------------------------------------------------------
# Flags
#
# -mfloat-abi=hard with fpv5-d16: the S32K344's Cortex-M7 has a
# double-precision FPU, and startup.S enables it (CPACR) before main.
# Warnings are strict and apply to every file, because every file is ours.
# -Og keeps the code debuggable while still optimising.
# ---------------------------------------------------------------------
ARCHFLAGS="-mcpu=cortex-m7 -mthumb -mfloat-abi=hard -mfpu=fpv5-d16"
WARNFLAGS="-Wall -Wextra -Wconversion -Wshadow"
CFLAGS="-std=c11 $ARCHFLAGS $WARNFLAGS -Og -g3 -ffunction-sections -fdata-sections ${EXTRA_CFLAGS:-}"
# startup.S uses #define and C comments, so it goes through the
# preprocessor.
ASFLAGS="$ARCHFLAGS -g3 -x assembler-with-cpp"

INCLUDES="-Iinclude \
-Ieth/inc \
-Ieth/cfg \
-Ieth/board \
-Ieth/mac_eqos \
-Ieth/phy \
-Ieth/net \
-Ieth/port/s32k344 \
-Isrc"

LDSCRIPT=Project_Settings/Linker_Files/S32K344_flash.ld

# The order is the link order, and the link order decides where each
# function lands in flash. It is kept identical to the build that the
# hardware tests ran on, so a rebuild reproduces that image exactly.
ASM_SOURCES="Project_Settings/Startup_Code/startup.S"
C_SOURCES="src/main.c \
src/App_Http.c \
src/App_Client.c \
Project_Settings/Startup_Code/boot_header.c \
eth/Eth_If.c \
eth/mac_eqos/Eth_Mac_Eqos.c \
eth/net/Eth_Arp.c \
eth/net/Eth_Icmp.c \
eth/net/Eth_Udp.c \
eth/net/Eth_Tcp.c \
eth/net/Eth_Dhcp.c \
eth/net/Eth_Ipv4.c \
eth/net/Eth_Net.c \
eth/phy/Eth_Phy_Ksz8091.c \
eth/port/s32k344/Eth_Port_S32K344.c"

NAME=Ethernet_FRDM_S32k344_Learning
OUT=build

# ---------------------------------------------------------------------
# Arguments
# ---------------------------------------------------------------------
ACTION=build
VERBOSE=${VERBOSE:-0}
for arg in "$@"; do
    case "$arg" in
        build|clean|flash) ACTION=$arg ;;
        -v|--verbose)      VERBOSE=1 ;;
        -h|--help)         sed -n '2,40p' "$0"; exit 0 ;;
        *) echo "build.sh: unknown argument '$arg'" >&2; exit 2 ;;
    esac
done

if [ "$ACTION" = clean ]; then
    rm -rf "./$OUT"
    echo "cleaned $OUT"
    exit 0
fi

run() {
    [ "$VERBOSE" = 1 ] && echo "  $*"
    "$@"
}

# ---------------------------------------------------------------------
# Compile
# ---------------------------------------------------------------------
mkdir -p "$OUT"
OBJECTS=""

for src in $ASM_SOURCES; do
    obj="$OUT/$(basename "$src" .S).o"
    echo "AS  $src"
    # shellcheck disable=SC2086
    run "$CC" $ASFLAGS -c "$src" -o "$obj"
    OBJECTS="$OBJECTS $obj"
done

for src in $C_SOURCES; do
    obj="$OUT/$(basename "$src" .c).o"
    echo "CC  $src"
    # shellcheck disable=SC2086
    run "$CC" $CFLAGS $INCLUDES -c "$src" -o "$obj"
    OBJECTS="$OBJECTS $obj"
done

# ---------------------------------------------------------------------
# Link
#
# -nostartfiles: startup.S is the whole start-up path, so the C library's
# own start files are not wanted. --print-memory-usage turns a silent
# overflow into a readable region report; the linker script's ASSERT
# catches the stack case on its own.
# ---------------------------------------------------------------------
echo "LD  $OUT/$NAME.elf"
# shellcheck disable=SC2086
run "$CC" $ARCHFLAGS -nostartfiles -T "$LDSCRIPT" \
    -Wl,--gc-sections \
    -Wl,-Map="$OUT/$NAME.map" \
    -Wl,--print-memory-usage \
    $OBJECTS -o "$OUT/$NAME.elf" -lc -lgcc -lnosys

# Intel hex only. A raw binary would span the gap between program flash
# (0x00400000) and the boot header in data flash (0x10000000) and come
# out at about 250 MB of padding.
if [ -n "$OBJCOPY" ]; then
    run "$OBJCOPY" -O ihex "$OUT/$NAME.elf" "$OUT/$NAME.hex"
fi

echo ""
if [ -n "$SIZE" ]; then
    "$SIZE" --format=berkeley "$OUT/$NAME.elf"
fi
echo ""
echo "built $OUT/$NAME.elf"

# ---------------------------------------------------------------------
# Flash, through the P&E GDB server that S32DS installs
# ---------------------------------------------------------------------
if [ "$ACTION" = flash ]; then
    PE=${PE_SERVER:-$(ls -d /c/NXP/S32DS.3.6.10/eclipse/plugins/com.pemicro.debug.gdbjtag.pne_*/win32/pegdbserver_console.exe 2>/dev/null | head -1)}
    if [ -z "$PE" ] || [ ! -x "$PE" ]; then
        echo "build.sh: P&E GDB server not found; set PE_SERVER." >&2
        exit 1
    fi
    echo "flashing..."
    "$PE" -startserver -singlesession \
          -device=NXP_S32K3xx_S32K344 -interface="${PE_INTERFACE:-USBMULTILINK}" -port=USB1 \
          -speed=5000 \
          -flashobjectfile="$(pwd -W 2>/dev/null || pwd)/$OUT/$NAME.elf" \
          -programmingtype=0 -quitafterprogramming -runafterprogramming
fi
