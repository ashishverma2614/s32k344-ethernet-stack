#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
# Shell equivalent of generate_docs.bat, for Git Bash / MSYS / CI.
set -e
cd "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"

DOXYGEN=$(command -v doxygen 2>/dev/null || true)
for c in "/c/Program Files/doxygen/bin/doxygen.exe" \
         "/c/Program Files (x86)/doxygen/bin/doxygen.exe" \
         "$LOCALAPPDATA/Programs/doxygen/bin/doxygen.exe"; do
    [ -n "$DOXYGEN" ] && break
    [ -x "$c" ] && DOXYGEN="$c"
done

if [ -z "$DOXYGEN" ]; then
    echo "ERROR: doxygen not found." >&2
    echo "  winget install --id DimitriVanHeesch.Doxygen" >&2
    exit 1
fi

echo "Using: $DOXYGEN"
"$DOXYGEN" --version
rm -rf html
"$DOXYGEN" Doxyfile
echo
echo "Documentation written to $(pwd)/html/index.html"
