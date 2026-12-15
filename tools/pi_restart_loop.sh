#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
# Stop and relaunch the overnight loop on the Pi. Lives in its own file so
# that the command line running it never contains the loop's name: a
# `pkill -f` from an ssh one-liner otherwise matches, and kills, the shell
# issuing it.
cd "$(dirname "$0")" || exit 1
pkill -f 'soak_loop\.sh' 2>/dev/null
sudo -n pkill -f 'pi_tests\.py' 2>/dev/null
sleep 1
if [ -f soak_pi.log ]; then
    n=1
    while [ -f "soak_pi_attempt$n.log" ]; do n=$((n+1)); done
    mv soak_pi.log "soak_pi_attempt$n.log"
fi
nohup ./soak_loop.sh >/dev/null 2>&1 &
sleep 3
echo "relaunched: $(head -1 soak_pi.log 2>/dev/null)"
pgrep -f 'soak_loop\.sh' | head -1
