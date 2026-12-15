#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
"""
Run on the Raspberry Pi that routes for the board. Proves the default route
leads to the internet: the board resolves a name through the name server
its DHCP lease gave it, fetches a page from that host, and asks a public
time server the time. Every verdict comes from something outside the board:
the Pi's own resolver, an HTTP status line from a real server, the Pi's
clock. Captures on eth0 and wlan0 show the same packets before and after
NAT.

    sudo python3 pi_internet_test.py --board 192.168.7.50 --name example.com
"""
import argparse, socket, subprocess, time, sys

def ctrl(board, cmd, timeout=2.0):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.settimeout(timeout)
    s.sendto(cmd.encode(), (board, 9))
    try:
        r = s.recv(1500).decode(errors="replace").strip()
    except socket.timeout:
        r = "<no reply>"
    s.close(); return r

def kv(line):
    out = {}
    for tok in line.split():
        if "=" in tok:
            k, v = tok.split("=", 1); out[k] = v
    return out

ap = argparse.ArgumentParser()
ap.add_argument("--board", default="192.168.7.50")
ap.add_argument("--name", default="example.com")
ap.add_argument("--ntp", default="time.cloudflare.com")
ap.add_argument("--capture", default="internet.pcap", help="capture file, written to the current directory by default")
args = ap.parse_args()

fails = 0
def verdict(name, ok, detail):
    global fails
    print("%-4s %s  %s" % (name, "PASS" if ok else "FAIL", detail)); sys.stdout.flush()
    if not ok: fails += 1

# What the Pi itself believes: the oracle for the board's answers.
pi_ips = sorted({ai[4][0] for ai in socket.getaddrinfo(args.name, 80, socket.AF_INET)})
ntp_ip = socket.gethostbyname(args.ntp)
print("Pi resolves %s -> %s ; %s -> %s" % (args.name, pi_ips, args.ntp, ntp_ip))

cap = subprocess.Popen(["tcpdump", "-U", "-i", "any", "-s", "0", "-w", args.capture,
                        "host", args.board, "or", "port", "53", "or", "port", "123", "or", "port", "80"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(1.5)

print("board:", ctrl(args.board, "ip")[:110])
print("route:", ctrl(args.board, "route " + pi_ips[0]))

# I1: DNS through the lease's name server (dnsmasq on this Pi, forwarding upstream).
print("dns:", ctrl(args.board, "dns " + args.name))
t0 = time.time(); c = {}
while time.time() - t0 < 5:
    c = kv(ctrl(args.board, "clients"))
    if c.get("dnsdone") == "1": break
    time.sleep(0.2)
verdict("I1", c.get("dnsdone") == "1" and c.get("rcode") == "0" and c.get("dnsip") in pi_ips,
        "board resolved %s to %s in %.1f s (Pi: %s)" % (args.name, c.get("dnsip"), time.time() - t0, pi_ips))

# I2: HTTP GET from that address, through the gateway and NAT.
target = c.get("dnsip") if c.get("dnsip") in pi_ips else pi_ips[0]
print("tcpget:", ctrl(args.board, "tcpget %s 80 %s" % (target, args.name)))
t0 = time.time()
while time.time() - t0 < 15:
    c = kv(ctrl(args.board, "clients"))
    if c.get("httpdone") == "1": break
    time.sleep(0.3)
head = ctrl(args.board, "clients").split("head=0 ", 1)[-1][:70]
verdict("I2", c.get("connected") == "1" and c.get("httpdone") == "1" and int(c.get("httpbytes", "0")) > 0 and head.startswith("HTTP/1."),
        "connected=%s bytes=%s in %.1f s, response starts: %r" % (c.get("connected"), c.get("httpbytes"), time.time() - t0, head))

# I3: SNTP from a public time server; the Pi's clock is the oracle.
print("sntp:", ctrl(args.board, "sntp " + ntp_ip))
t0 = time.time()
while time.time() - t0 < 5:
    c = kv(ctrl(args.board, "clients"))
    if c.get("sntpdone") == "1": break
    time.sleep(0.2)
now = int(time.time()); board_t = int(c.get("unix", "0"))
verdict("I3", c.get("sntpdone") == "1" and abs(board_t - now) <= 5,
        "board says %d, Pi says %d, difference %d s, round trip %s ms (%s)" % (board_t, now, board_t - now, c.get("rtt"), time.ctime(board_t) if board_t else "-"))

time.sleep(1); cap.terminate(); cap.wait()
# The same request before and after NAT: on eth0 from the board, on wlan0 from the Pi.
summ = subprocess.run(["tshark", "-r", args.capture, "-Y", "tcp.flags.syn==1 && tcp.flags.ack==0 && tcp.port==80",
                       "-T", "fields", "-e", "frame.interface_name", "-e", "ip.src", "-e", "ip.dst"],
                      capture_output=True, text=True).stdout.strip()
print("SYNs to port 80 in the capture (interface, src, dst):"); print("  " + summ.replace("\n", "\n  "))
print("capture saved:", args.capture)
sys.exit(fails)
