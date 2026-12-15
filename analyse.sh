#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
# =====================================================================
# analyse.sh - run static analysis over the Ethernet stack
#
# WHY THIS EXISTS
#   build.sh proves the code compiles clean at -Wall -Wextra
#   -Wconversion -Wshadow. That catches the essential-type and shadowing
#   families but nothing about data flow across a whole translation
#   unit. cppcheck does the second job, and pinning the exact command
#   line here means a finding can be reproduced and argued about rather
#   than quoted from somebody's terminal history.
#
# USAGE
#   ./analyse.sh              analyse eth/, src/, include/, the start-up
#                             code and host/
#   ./analyse.sh -v           echo the command line before running it
#   CPPCHECK=/path ./analyse.sh   use a specific cppcheck binary
#
# EXIT STATUS
#   0 when the tree is clean, 1 when cppcheck reported anything. The
#   --error-exitcode is what makes this usable from a hook or from CI.
#
# ON MISRA
#   cppcheck ships a MISRA C:2012 addon, but it is useless without
#   --rule-texts pointing at the rule wording, and that wording is
#   copyrighted by MISRA and is not redistributable - so neither the
#   Windows installer nor this repository contains it. The addon script
#   itself (addons/misra.py) is also absent from the Windows MSI. What
#   runs here is therefore cppcheck's own check set, NOT a MISRA
#   compliance run: it overlaps MISRA in places (8.7, 2.1, 8.13) but
#   measures nothing about the other ~140 rules. Compliance against the
#   published rule set needs a licensed tool. Do not read the exit
#   status of this script as a compliance statement.
# =====================================================================

set -e
set -u

PROJECT_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
cd "$PROJECT_ROOT"

# ---------------------------------------------------------------------
# Locate cppcheck. The winget package installs to Program Files with no
# PATH entry, so that location is tried before falling back to PATH.
# ---------------------------------------------------------------------
if [ -n "${CPPCHECK:-}" ]; then
    CC_TOOL="$CPPCHECK"
elif [ -x "/c/Program Files/Cppcheck/cppcheck.exe" ]; then
    CC_TOOL="/c/Program Files/Cppcheck/cppcheck.exe"
elif command -v cppcheck >/dev/null 2>&1; then
    CC_TOOL=cppcheck
else
    echo "analyse.sh: cppcheck not found." >&2
    echo "  install with: winget install --id Cppcheck.Cppcheck" >&2
    echo "  or set CPPCHECK to the executable." >&2
    exit 1
fi

VERBOSE=0
for arg in "$@"; do
    case "$arg" in
        -v|--verbose) VERBOSE=1 ;;
        -h|--help)    sed -n '2,36p' "$0"; exit 0 ;;
        *) echo "analyse.sh: unknown argument '$arg'" >&2; exit 2 ;;
    esac
done

# ---------------------------------------------------------------------
# What is analysed.
#
# Every C file in the repository: all of it is this project's own code.
# Build output directories are skipped.
# ---------------------------------------------------------------------
TARGETS="eth src include Project_Settings/Startup_Code host"

INCLUDES="-Iinclude \
-Ieth/inc \
-Ieth/cfg \
-Ieth/board \
-Ieth/mac_eqos \
-Ieth/phy \
-Ieth/net \
-Ieth/port/s32k344 \
-Isrc"

EXCLUDES="-ibuild -iDebug_FLASH -iRelease_FLASH -ihost/build"

# ---------------------------------------------------------------------
# Options.
#
# --platform=arm32-wchar_t4 matches the Cortex-M7 target: 32-bit int and
# pointer, 4-byte wchar_t. Left at the host default, cppcheck reasons
# about a 64-bit machine and mis-sizes every integer promotion.
#
# --force checks every combination of the ETH_CFG_* feature macros
# instead of the first twelve, so a fault in the interrupt path or in a
# disabled protocol cannot hide behind a #if.
#
# --inline-suppr honours the "cppcheck-suppress" comments in the source.
# Every one of those is accompanied by a comment saying why the finding
# was accepted; none of them is silent.
# ---------------------------------------------------------------------
OPTIONS="--enable=all \
--std=c11 \
--language=c \
--platform=arm32-wchar_t4 \
--check-level=exhaustive \
--force \
--inline-suppr \
--error-exitcode=1"

# ---------------------------------------------------------------------
# Project-wide accepted deviations.
#
# variableScope
#   The stack declares every local at the top of its function, one
#   declaration block per function, so a reader can see the whole frame
#   at a glance and so no object is introduced part-way through a
#   sequence of hardware steps. cppcheck would push each of them into
#   the innermost block that uses it - about seventy sites. MISRA
#   C:2012 does not require that (Rule 8.9 is about static storage
#   duration), the convention is applied consistently across the whole
#   tree, and rewriting seventy declarations in code that is proven on
#   hardware buys nothing. Deviation accepted deliberately, project
#   wide, rather than annotated seventy times.
#
# missingIncludeSystem
#   Informational, and cppcheck's own message says standard library
#   headers do not need to be provided. Supplying the newlib headers
#   makes it worse, not better: sys/_intsup.h needs GCC's predefined
#   __INTPTR_TYPE__ and friends, and without them cppcheck aborts every
#   file with "no working configuration".
#
# checkersReport
#   Informational summary of which checkers ran, not a finding.
# ---------------------------------------------------------------------
SUPPRESS="--suppress=variableScope \
--suppress=missingIncludeSystem \
--suppress=checkersReport"

if [ "$VERBOSE" -ne 0 ]; then
    echo "  $CC_TOOL $OPTIONS $SUPPRESS $INCLUDES $EXCLUDES $TARGETS"
fi

echo "$("$CC_TOOL" --version)"
echo ""

# shellcheck disable=SC2086
"$CC_TOOL" $OPTIONS $SUPPRESS $INCLUDES $EXCLUDES \
    --template='{file}:{line}:{severity}:{id}:{message}' \
    $TARGETS

echo ""
echo "analyse.sh: clean"
