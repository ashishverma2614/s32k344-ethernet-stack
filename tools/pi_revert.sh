#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
# Undo the Raspberry Pi bench setup described in doc/TEST_PLAN.md, Tier 6.
# Run on the Pi:  sudo sh pi_revert.sh
# Each step is safe to repeat; missing pieces are skipped.
set -u

echo "1. stop the overnight loop and any harness process"
pkill -f 'soak_loop\.sh' 2>/dev/null; pkill -f 'pi_tests\.py' 2>/dev/null; pkill -f 'tcpdump -U -i eth0' 2>/dev/null
echo "   done"

echo "2. dnsmasq: remove the bench DHCP/DNS server config"
rm -f /etc/dnsmasq.d/bench.conf
if command -v systemctl >/dev/null; then
    systemctl stop dnsmasq 2>/dev/null
    systemctl disable dnsmasq 2>/dev/null
fi
echo "   dnsmasq stopped and disabled (uninstall with: sudo apt remove dnsmasq)"

echo "3. eth0: remove the static 192.168.7.1 profile so eth0 uses DHCP again"
if command -v nmcli >/dev/null; then
    nmcli con down bench 2>/dev/null
    nmcli con delete bench 2>/dev/null
    nmcli dev connect eth0 2>/dev/null || true
fi
echo "   done"

echo "4. kernel forwarding: remove the bench sysctl (Docker sets its own)"
rm -f /etc/sysctl.d/90-bench.conf
echo "   done"

echo "5. NAT and forwarding rules for 192.168.7.0/24"
iptables -t nat -D POSTROUTING -s 192.168.7.0/24 -o wlan0 -j MASQUERADE 2>/dev/null
iptables -D DOCKER-USER -i eth0 -o wlan0 -j ACCEPT 2>/dev/null
iptables -D DOCKER-USER -i wlan0 -o eth0 -m state --state RELATED,ESTABLISHED -j ACCEPT 2>/dev/null
if command -v netfilter-persistent >/dev/null; then netfilter-persistent save 2>/dev/null; fi
echo "   done"

echo "6. passwordless sudo for the bench"
rm -f /etc/sudoers.d/bench
echo "   done"

echo "7. what is left (delete by hand if you want): ~/bench/ and the ssh key line in ~/.ssh/authorized_keys"
echo
echo "current state:"
ip -br addr | grep -E "eth0|wlan0"
ip route show default
systemctl is-active dnsmasq 2>/dev/null || true
