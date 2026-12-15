#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
# Overnight: the Linux-peer batteries, repeated. Stops at the first failure.
n=0
while true; do
  n=$((n+1))
  echo "=== round $n $(date +%H:%M:%S)" >> soak_pi.log
  sudo -n python3 pi_tests.py --board 192.168.7.50 --only L,C,H --capture /tmp/soak_round.pcap >> soak_pi.log 2>&1 || { echo "=== FAILED in round $n" >> soak_pi.log; break; }
done
