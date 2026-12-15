#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
"""
A small DHCP server and a routing observer, for the bench in TEST_PLAN.md
Tier 2.7. Runs on the PC's USB adapter and is the external oracle: it
logs every message with a timestamp and it decides what the board gets.

    python tools/dhcp_server.py --iface 169.254.6.244 --offer 169.254.6.50
        --mask 255.255.255.0 --router 169.254.6.244 --lease 40
        --observe 9999 --duration 120

--no-router omits option 3 (negative control for D6).
--nak answers every REQUEST with NAK (exercises the client's INIT path).

The observer binds UDP --observe on 0.0.0.0 and logs every datagram with
its source; a datagram for the PC's *other* address that arrives here must
have come through the gateway, which is the whole point of D6.
"""
import argparse, socket, struct, sys, time, threading

def ip2b(s): return socket.inet_aton(s)
def b2ip(b): return socket.inet_ntoa(b)
def ts(): return time.strftime("%H:%M:%S") + ".%03d" % int((time.time() % 1) * 1000)

def log(msg):
    print("%s %s" % (ts(), msg)); sys.stdout.flush()

def parse_options(data):
    opts = {}
    i = 240
    while i < len(data):
        code = data[i]
        if code == 255: break
        if code == 0: i += 1; continue
        ln = data[i + 1]
        opts[code] = data[i + 2:i + 2 + ln]
        i += 2 + ln
    return opts

def build_reply(req, msgtype, args, server_ip):
    xid = req[4:8]
    chaddr = req[28:44]
    yiaddr = ip2b(args.offer) if msgtype != 6 else b"\0\0\0\0"
    flags = req[10:12]
    hdr = struct.pack("!BBBB", 2, 1, 6, 0) + xid + b"\0\0" + flags
    hdr += b"\0\0\0\0" + yiaddr + ip2b(server_ip) + b"\0\0\0\0" + chaddr + b"\0" * 192
    opts = bytes([53, 1, msgtype, 54, 4]) + ip2b(server_ip)
    if msgtype != 6:
        opts += bytes([1, 4]) + ip2b(args.mask)
        if not args.no_router:
            opts += bytes([3, 4]) + ip2b(args.router)
        opts += bytes([51, 4]) + struct.pack("!I", args.lease)
        opts += bytes([6, 4]) + ip2b("8.8.8.8")
    opts += bytes([255])
    msg = hdr + b"\x63\x82\x53\x63" + opts
    return msg + b"\0" * max(0, 300 - len(msg))

MSG = {1: "DISCOVER", 2: "OFFER", 3: "REQUEST", 4: "DECLINE", 5: "ACK", 6: "NAK", 7: "RELEASE", 8: "INFORM"}

def serve(args):
    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    rx.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    rx.bind(("0.0.0.0", 67))
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    tx.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    tx.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    tx.bind((args.iface, 67))
    log("dhcp: listening on 0.0.0.0:67, replying from %s, offering %s/%s router %s lease %ss%s" %
        (args.iface, args.offer, args.mask, "none" if args.no_router else args.router, args.lease,
         " (NAK mode)" if args.nak else ""))
    # A unicast to <iface>:67 is delivered to the socket bound to that exact
    # address, the broadcast to the wildcard one: read both, or renewals
    # (unicast to the server, RFC 2131 4.4.5) vanish into the tx socket.
    import select
    last_key, last_t = None, 0.0
    end = time.time() + args.duration
    while time.time() < end:
        ready, _, _ = select.select([rx, tx], [], [], 0.5)
        if not ready:
            continue
        sock = ready[0]
        data, peer = sock.recvfrom(1500)
        how = "unicast" if sock is tx else "broadcast"
        # Windows hands a broadcast to both sockets: answer each message once.
        key = (data[4:8], data[240:243])
        if key == last_key and time.time() - last_t < 0.2:
            continue
        last_key, last_t = key, time.time()
        if len(data) < 240 or data[0] != 1 or data[236:240] != b"\x63\x82\x53\x63":
            log("dhcp: ignored %d bytes from %s" % (len(data), peer)); continue
        opts = parse_options(data)
        mt = opts.get(53, b"\0")[0]
        mac = ":".join("%02x" % b for b in data[28:34])
        if args.mac and mac.lower() != args.mac.lower():
            log("dhcp: %-8s from %s ignored (not %s)" % (MSG.get(mt, str(mt)), mac, args.mac)); continue
        xid = struct.unpack("!I", data[4:8])[0]
        host = opts.get(12, b"").decode("ascii", "replace")
        ciaddr = b2ip(data[12:16]); req_ip = b2ip(opts[50]) if 50 in opts else "-"
        sid = b2ip(opts[54]) if 54 in opts else "-"
        bcast = "B" if (data[10] & 0x80) else "u"
        log("dhcp: %-8s from %s (%s, %s) xid=%08x flags=%s ciaddr=%s req=%s server=%s host=%s secs=%d" %
            (MSG.get(mt, str(mt)), mac, peer[0], how, xid, bcast, ciaddr, req_ip, sid, host, struct.unpack("!H", data[8:10])[0]))
        if mt == 1:
            reply, name = build_reply(data, 2, args, args.iface), "OFFER"
        elif mt == 3:
            if args.nak or (req_ip not in ("-", args.offer) and ciaddr not in (args.offer,)):
                reply, name = build_reply(data, 6, args, args.iface), "NAK"
            else:
                reply, name = build_reply(data, 5, args, args.iface), "ACK"
        else:
            continue
        # Broadcast if the client asked (flag) or has no address; else unicast to ciaddr.
        if (data[10] & 0x80) or ciaddr == "0.0.0.0":
            dest = ("255.255.255.255", 68)
        else:
            dest = (ciaddr, 68)
        tx.sendto(reply, dest)
        log("dhcp: %-8s to %s:%d  yiaddr=%s" % (name, dest[0], dest[1], args.offer if name != "NAK" else "-"))
    log("dhcp: done")

def observe(args):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", args.observe))
    s.settimeout(0.5)
    log("observe: listening on 0.0.0.0:%d (a datagram for another of this PC's addresses came through the gateway)" % args.observe)
    end = time.time() + args.duration
    while time.time() < end:
        try:
            data, peer = s.recvfrom(1500)
        except socket.timeout:
            continue
        log("observe: %d bytes from %s:%d: %r" % (len(data), peer[0], peer[1], data[:40]))
        try:
            s.sendto(b"observed " + data, peer)
        except OSError as e:
            log("observe: reply failed: %s" % e)

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--iface", required=True)
    ap.add_argument("--offer", required=True)
    ap.add_argument("--mask", default="255.255.255.0")
    ap.add_argument("--router", default=None)
    ap.add_argument("--no-router", action="store_true")
    ap.add_argument("--nak", action="store_true")
    ap.add_argument("--lease", type=int, default=40)
    ap.add_argument("--mac", default="02:00:00:00:00:01", help="only this client is served; '' for any")
    ap.add_argument("--observe", type=int, default=9999)
    ap.add_argument("--duration", type=int, default=120)
    args = ap.parse_args()
    if args.router is None: args.router = args.iface
    t = threading.Thread(target=observe, args=(args,), daemon=True)
    t.start()
    serve(args)
