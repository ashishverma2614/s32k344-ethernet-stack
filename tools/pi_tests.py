#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
"""
The wire tests, run on the Raspberry Pi that is the board's peer and router.
Tier 6 of doc/TEST_PLAN.md: the B, C and HTTP batteries with Linux as the
peer (L1..L17), then the netem cases (N1..N4) with loss, delay and
reordering applied on the Pi's eth0 towards the board, and a capture
hygiene check (N5) over everything.

    sudo python3 pi_tests.py --board 192.168.7.50 [--only L,N]

Needs root for netem and tcpdump.
"""
import argparse, os, random, socket, subprocess, sys, time, threading, urllib.request, http.client

BOARD = "192.168.7.50"
IFACE = "eth0"
fails = []
rng = random.Random(4242)

# ---------------------------------------------------------------- helpers
def ctrl(cmd, timeout=2.0):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.settimeout(timeout)
    s.sendto(cmd.encode(), (BOARD, 9))
    try: r = s.recv(1500).decode(errors="replace").strip()
    except socket.timeout: r = "<no reply>"
    s.close(); return r

def stats():
    out = {}
    for tok in ctrl("stats").split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            try: out[k] = int(v)
            except ValueError: out[k] = v
    return out

def info(n):
    return {t.split("=", 1)[0]: t.split("=", 1)[1] for t in ctrl("info %d" % n).split() if "=" in t}

def delta(a, b, keys):
    return " ".join("%s=%d" % (k, b.get(k, 0) - a.get(k, 0)) for k in keys)

def verdict(name, ok, detail):
    print("%-4s %s  %s" % (name, "PASS" if ok else "FAIL", detail)); sys.stdout.flush()
    if not ok: fails.append(name)

def data(n):
    return bytes(rng.getrandbits(8) for _ in range(n)) if n < 4096 else os.urandom(n)

def pi_tx_dropped():
    """Packets the Pi's own NIC driver (bcmgenet) discarded on transmit. A SYN
    that never reaches the board shows up here, not in any board counter."""
    try:
        with open("/sys/class/net/%s/statistics/tx_dropped" % IFACE) as f: return int(f.read().strip())
    except OSError: return 0

def connect(timeout=10.0, patience=70.0):
    """A refusal means both blocks are busy, usually one in TIME-WAIT for
    60 s after a case where the board closed first: wait it out."""
    t0 = time.time()
    while True:
        try:
            s = socket.create_connection((BOARD, 7), timeout=timeout)
            s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            return s
        except ConnectionRefusedError:
            if time.time() - t0 > patience: raise
            time.sleep(2)

def echo(sock, payload, chunk=4096, stall=60.0):
    """Interleaved write and read so the echo never deadlocks."""
    sock.setblocking(False)
    got = bytearray(); w = 0; n = len(payload); t0 = time.time(); last = time.time()
    import select
    while len(got) < n:
        wl = [sock] if w < n else []
        r, wr_, _ = select.select([sock], wl, [], 1.0)
        if wr_:
            k = sock.send(payload[w:w + chunk]); w += k; last = time.time()
        if r:
            b = sock.recv(65536)
            if not b: raise RuntimeError("EOF after %d of %d" % (len(got), n))
            got += b; last = time.time()
        if time.time() - last > stall: raise RuntimeError("stall at %d of %d" % (len(got), n))
    sock.setblocking(True)
    return bytes(got) == payload, time.time() - t0

def wait_blocks_idle(seconds=70):
    """Both blocks CLOSED. TIME-WAIT is idle but cannot accept, so it does
    not count; it clears within 60 s."""
    t0 = time.time()
    while time.time() - t0 < seconds:
        if all(info(k).get("st") == "0" for k in (0, 1)): return True
        time.sleep(2)
    return False

def netem(spec):
    subprocess.run(["tc", "qdisc", "del", "dev", IFACE, "root"], stderr=subprocess.DEVNULL)
    if spec:
        subprocess.run(["tc", "qdisc", "add", "dev", IFACE, "root", "netem"] + spec.split(), check=True)

# ---------------------------------------------------------------- Tier B on Linux
def tier_L():
    wait_blocks_idle(70)   # a block in TIME-WAIT from a previous run holds for 60 s
    print("== L1 echo sizes")
    s = connect(); ok = True
    for n in (1, 2, 3, 100, 512, 1000, 1460, 1461, 2048, 2920, 4096, 4380, 4381, 8191, 8192):
        same, dt = echo(s, data(n), 8192)
        ok = ok and same
        if not same: print("   mismatch at", n)
    s.close(); verdict("L1", ok, "15 sizes, 1..8192")

    print("== L2 bulk 256 KB")
    s0 = stats(); s = connect(); same, dt = echo(s, data(262144)); s.close(); time.sleep(0.4); s1 = stats()
    verdict("L2", same and s1["rtx"] == s0["rtx"] and s1["frtx"] == s0["frtx"],
            "%.2f s, %.0f KB/s both ways, %s" % (dt, 2 * 256 / dt, delta(s0, s1, ["rtx", "frtx", "dupt", "oooh", "mrxd"])))

    print("== L5 two clients")
    a, b = connect(), connect(); res = {}
    def run(tag, sk): res[tag] = echo(sk, data(65536), 2048)
    ta = threading.Thread(target=run, args=("a", a)); tb = threading.Thread(target=run, args=("b", b))
    ta.start(); tb.start(); ta.join(); tb.join(); a.close(); b.close()
    verdict("L5", res["a"][0] and res["b"][0], "2 x 64 KB in %.2f / %.2f s" % (res["a"][1], res["b"][1]))

    print("== L4 board as client")
    lst = socket.socket(); lst.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); lst.bind(("192.168.7.1", 0)); lst.listen(1)
    port = lst.getsockname()[1]; lst.settimeout(5)
    # "err" here is ETH_E_NO_DATA: the board asked ARP for our address and
    # has nowhere to park the request; an application retries, so do we.
    for attempt in range(4):
        rep = ctrl("connect %d" % port)
        if rep == "ok": break
        time.sleep(0.5)
    try:
        c, peer = lst.accept(); c.settimeout(5); hello = c.recv(64)
        c.sendall(b"ping from pi"); ech = c.recv(64); c.shutdown(socket.SHUT_WR)
        eof = c.recv(64); c.close()
        verdict("L4", hello.startswith(b"HELLO FROM S32K344") and ech == b"ping from pi" and eof == b"", "connect -> %s, hello %r, echo %r, EOF %r" % (rep, hello.strip(), ech, eof == b""))
    except Exception as e:
        verdict("L4", False, "connect -> %s, %s" % (rep, e))
    lst.close()

    print("== L3 board closes first (Linux peer)")
    s0 = stats(); s = connect(); same, _ = echo(s, data(100)); lport = s.getsockname()[1]
    blk = next((k for k in (0, 1) if info(k).get("st") == "4" and info(k).get("rport") == str(lport)), -1)
    rep = ctrl("close %d" % blk); s.settimeout(3)
    eof = s.recv(16)
    time.sleep(0.4)   # Linux may delay the ACK of our FIN by up to 200 ms; FIN-WAIT-2 needs it.
    half = info(blk); s.shutdown(socket.SHUT_WR); time.sleep(0.3); after = info(blk); s.close(); time.sleep(0.3); final = info(blk); s1 = stats()
    verdict("L3", eof == b"" and half.get("st") == "6" and after.get("st") == "10" and final.get("st") == "10" and s1["rstr"] == s0["rstr"],
            "EOF=%s, FIN-WAIT-2 while held=%s, TIME-WAIT after our FIN=%s, still after close=%s, RSTs from Linux=%d" % (eof == b"", half.get("st"), after.get("st"), final.get("st"), s1["rstr"] - s0["rstr"]))

    print("== L7 flood: 300 connections")
    # A connection that is neither served nor refused within 3 s means the SYN
    # (and its 1 s retransmission) got no answer at all. Seen twice in ~3000
    # connections on this bench, each time with the Pi's own tx_dropped
    # counter moving; the board's MAC count matched the wire. So: retry once,
    # and print the counters that say where the SYN went.
    s0 = stats(); txd0 = pi_tx_dropped(); served = refused = other = retried = 0; t0 = time.time(); held = []
    for i in range(300):
        for attempt in range(2):
            try:
                c = socket.create_connection((BOARD, 7), timeout=3); served += 1; held.append(c); break
            except ConnectionRefusedError: refused += 1; break
            except Exception:
                if attempt == 0: retried += 1; time.sleep(1.0)
                else: other += 1
        if len(held) >= 2:
            for h in held: h.close()
            held = []
    for h in held: h.close()
    dt = time.time() - t0; time.sleep(0.5); s1 = stats(); txd1 = pi_tx_dropped()
    wait_blocks_idle(5)
    s = connect(); same, _ = echo(s, data(3000)); s.close()
    verdict("L7", other == 0 and same, "%.1f s: served=%d refused=%d unanswered-then-retried=%d unresolved=%d; board busy=%d acc=%d mrx=%d mrxd=%d; pi tx_dropped=%d; echo afterwards %s" % (
        dt, served, refused, retried, other, s1["busy"] - s0["busy"], s1["acc"] - s0["acc"], s1.get("mrx", 0) - s0.get("mrx", 0), s1.get("mrxd", 0) - s0.get("mrxd", 0), txd1 - txd0, same))

# ---------------------------------------------------------------- Tier C on Linux
def loss_case(name, drop, kb, must, stall=90):
    # Under 1-in-5 loss both ways the board's backoff can legitimately be
    # silent for 1+2+4+8+16+32 s before it gives up at 8 retries; the
    # harness must outlast that, so that an abort shows as a counter and
    # not as the harness losing patience (it did once, in round 9).
    ctrl("drop 0 0"); s0 = stats(); s = connect(); ctrl("drop " + drop)
    try: same, dt = echo(s, data(kb * 1024), 4096, stall=stall)
    finally: ctrl("drop 0 0")
    s.close(); time.sleep(0.5); s1 = stats()
    ok = same and all((s1.get(m, 0) - s0.get(m, 0)) > 0 for m in must) and s1["ab"] == s0["ab"]
    verdict(name, ok, "%.1f s %s" % (dt, delta(s0, s1, ["rtx", "frtx", "bko", "dupr", "dupt", "oooh", "ooom", "dtx", "drx", "ab", "mrxd"])))

def tier_C():
    print("== L8 drop 1/20 out"); loss_case("L8", "20 0", 256, ["dtx"])
    print("== L9 drop 1/20 in");  loss_case("L9", "0 20", 256, ["dupt", "oooh", "drx"])
    print("== L10 drop 1/5 both"); loss_case("L10", "5 5", 64, ["rtx", "bko", "dtx", "drx"], stall=200)
    print("== L11 drop the SYN-ACK")
    ctrl("drop 0 0"); s0 = stats(); ctrl("drop 1 0"); t0 = time.time()
    c = socket.socket(); c.settimeout(12); ok = False; err = ""
    def release(): time.sleep(1.5); ctrl("drop 0 0")
    threading.Thread(target=release).start()
    try: c.connect((BOARD, 7)); ok = True
    except Exception as e: err = str(e)
    dt = time.time() - t0; s1 = stats()
    if ok:
        same, _ = echo(c, data(500)); c.close()
    verdict("L11", ok and same, "connected=%s after %.1f s %s %s" % (ok, dt, delta(s0, s1, ["synr", "rtx", "dtx"]), err))
    print("== L12 drop our FIN")
    ctrl("drop 0 0"); s = connect(); echo(s, data(100)); lport = s.getsockname()[1]
    blk = next((k for k in (0, 1) if info(k).get("st") == "4" and info(k).get("rport") == str(lport)), -1)
    s0 = stats(); ctrl("drop 1 0"); s.close(); time.sleep(1.5); mid = info(blk); ctrl("drop 0 0"); time.sleep(5); s1 = stats(); end = info(blk)
    verdict("L12", mid.get("st") == "9" and s1["rtx"] > s0["rtx"] and s1["cc"] == s0["cc"] + 1 and end.get("st") == "0",
            "LAST-ACK during loss=%s, %s, freed=%s" % (mid.get("st") == "9", delta(s0, s1, ["rtx", "cc", "ab"]), end.get("st") == "0"))

# ---------------------------------------------------------------- HTTP on Linux
def http_get(path, timeout=8):
    c = http.client.HTTPConnection(BOARD, 80, timeout=timeout); c.request("GET", path); r = c.getresponse()
    body = r.read(); ct = r.getheader("Content-Type", ""); c.close(); return r.status, ct, body

def tier_H():
    print("== L13 GET /"); st, ct, body = http_get("/")
    verdict("L13", st == 200 and "text/html" in ct and b"Uptime" in body and b"Segments received" in body, "status=%d type=%s length=%d" % (st, ct, len(body)))
    print("== L14 GET /nothing"); st, ct, body = http_get("/nothing"); verdict("L14", st == 404, "status=%d" % st)
    print("== L15 100 sequential"); t0 = time.time(); ok = sum(1 for _ in range(100) if http_get("/")[0] == 200); dt = time.time() - t0; time.sleep(0.8)
    st0, st1 = info(0).get("st"), info(1).get("st")
    verdict("L15", ok == 100 and st0 in ("0", "10") and st1 in ("0", "10"), "%d of 100 in %.1f s; blocks %s %s" % (ok, dt, st0, st1))
    print("== L16 8 at once"); res = []
    def one():
        try: res.append(http_get("/", 5)[0])
        except Exception as e: res.append(str(e)[:30])
    th = [threading.Thread(target=one) for _ in range(8)]; t0 = time.time()
    for t in th: t.start()
    for t in th: t.join(6)
    dt = time.time() - t0; okc = sum(1 for r in res if r == 200); hung = 8 - len(res)
    time.sleep(0.5); after = http_get("/")[0]
    verdict("L16", hung == 0 and okc >= 1 and after == 200, "%.1f s: 200=%d other=%s unresolved=%d, afterwards %d" % (dt, okc, [r for r in res if r != 200], hung, after))
    print("== L17 silence then garbage")
    c = socket.create_connection((BOARD, 80), timeout=6); t0 = time.time(); line = c.recv(256).split(b"\n")[0]; dt = time.time() - t0; c.close()
    c2 = socket.create_connection((BOARD, 80), timeout=4); c2.sendall(b"XYZZY no request\r\n\r\n"); line2 = c2.recv(256).split(b"\n")[0]; c2.close(); time.sleep(0.8)
    verdict("L17", b"408" in line and b"400" in line2 and info(0).get("st") != "4" and info(1).get("st") != "4", "%r after %.1f s; %r" % (line, dt, line2))

# ---------------------------------------------------------------- netem
def tier_N():
    print("== N1 netem loss 5% toward the board, 256 KB")
    netem("loss 5%"); s0 = stats(); s = connect(); same, dt = echo(s, data(262144), 4096, stall=90); s.close(); time.sleep(0.5); s1 = stats(); netem("")
    verdict("N1", same and s1["dupt"] > s0["dupt"] and s1["oooh"] > s0["oooh"] and s1["ab"] == s0["ab"], "%.1f s %s" % (dt, delta(s0, s1, ["rtx", "frtx", "dupt", "oooh", "ooom", "oood", "ab"])))

    print("== N2 netem delay 100 ms toward the board, 256 KB")
    netem("delay 100ms"); s0 = stats(); s = connect(); lport = s.getsockname()[1]
    same, dt = echo(s, data(262144), 4096, stall=90)
    blk = next((k for k in (0, 1) if info(k).get("rport") == str(lport)), 0); inf = info(blk); s.close(); time.sleep(0.5); s1 = stats(); netem("")
    srtt = int(inf.get("srtt", "0")); rto = int(inf.get("rto", "0"))
    verdict("N2", same and 100 <= srtt <= 130 and rto >= srtt and s1["rtx"] == s0["rtx"], "%.1f s, srtt=%d ms rto=%d ms, %s" % (dt, srtt, rto, delta(s0, s1, ["rtx", "frtx", "ab"])))

    print("== N3 netem reorder 25% gap 3 delay 10 ms, 256 KB")
    netem("delay 10ms reorder 25% 50% gap 3"); s0 = stats(); s = connect(); same, dt = echo(s, data(262144), 4096, stall=90); s.close(); time.sleep(0.5); s1 = stats(); netem("")
    verdict("N3", same and s1["oooh"] > s0["oooh"] and s1["ab"] == s0["ab"], "%.1f s %s" % (dt, delta(s0, s1, ["oooh", "ooom", "oood", "dupt", "rtx", "frtx", "ab"])))

    print("== N4 netem delay 200 ms loss 5% plus board drop 1/20, 128 KB")
    netem("delay 200ms loss 5%"); ctrl("drop 0 0"); s0 = stats(); s = connect(); ctrl("drop 20 0")
    try: same, dt = echo(s, data(131072), 4096, stall=200)
    finally: ctrl("drop 0 0"); netem("")
    s.close(); time.sleep(0.5); s1 = stats()
    verdict("N4", same and s1["ab"] == s0["ab"], "%.1f s %s" % (dt, delta(s0, s1, ["rtx", "frtx", "bko", "dupt", "oooh", "dtx", "ab"])))

# ---------------------------------------------------------------- main
ap = argparse.ArgumentParser()
ap.add_argument("--board", default=BOARD)
ap.add_argument("--only", default="L,C,H,N")
ap.add_argument("--capture", default="tests.pcap", help="capture file, written to the current directory by default")
args = ap.parse_args(); BOARD = args.board
if os.path.exists(args.capture): os.remove(args.capture)   # tcpdump cannot overwrite its own earlier file in a sticky /tmp
T_START = time.time()
cap_err = open(args.capture + ".err", "w")
cap = subprocess.Popen(["tcpdump", "-U", "-i", IFACE, "-s", "0", "-w", args.capture, "host", BOARD], stdout=subprocess.DEVNULL, stderr=cap_err)
time.sleep(1); netem("")
if cap.poll() is not None:
    cap_err.close()
    sys.exit("capture did not start (tcpdump exit %s): %s" % (cap.returncode, open(args.capture + ".err").read().strip()))
print("board:", ctrl("ip")[:120])
try:
    if "L" in args.only: tier_L()
    if "C" in args.only: wait_blocks_idle(70); tier_C()
    if "H" in args.only: wait_blocks_idle(70); tier_H()
    if "N" in args.only: wait_blocks_idle(70); tier_N()
finally:
    netem(""); ctrl("drop 0 0"); time.sleep(1); cap.terminate(); cap.wait()
# N5: capture hygiene, everything the board sent.
cap_err.close()
if (not os.path.exists(args.capture)) or os.path.getmtime(args.capture) < T_START:
    verdict("N5", False, "capture missing or stale: %s" % args.capture); print("capture:", args.capture, "failures:", fails); sys.exit(len(fails))
bad = subprocess.run(["tshark", "-r", args.capture, "-o", "ip.check_checksum:TRUE", "-o", "udp.check_checksum:TRUE", "-o", "tcp.check_checksum:TRUE",
                      "-Y", "ip.src==%s && (ip.checksum.status==bad || udp.checksum.status==bad || tcp.checksum.status==bad)" % BOARD], capture_output=True, text=True).stdout.count("\n")
rsts = subprocess.run(["tshark", "-r", args.capture, "-Y", "ip.src==%s && tcp.flags.reset==1" % BOARD, "-T", "fields", "-e", "tcp.srcport"], capture_output=True, text=True).stdout.split()
retx = subprocess.run(["tshark", "-r", args.capture, "-Y", "ip.src==%s && tcp.analysis.retransmission" % BOARD], capture_output=True, text=True).stdout.count("\n")
verdict("N5", bad == 0, "bad checksums from the board: %d; RSTs from the board: %d; segments tshark calls retransmissions from the board: %d (the injected-loss cases account for them)" % (bad, len(rsts), retx))
print("capture:", args.capture, "failures:", fails)
sys.exit(len(fails))
