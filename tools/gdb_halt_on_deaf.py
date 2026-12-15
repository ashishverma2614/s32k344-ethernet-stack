#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
"""
Like gdb_halt.py, but the halt is triggered by the board going silent.

Runs a gdb script whose last action before the report is a foreground
`continue`, then polls the board's control port (UDP 9, `stats`) every
--period seconds. After --misses consecutive unanswered polls, or after
--seconds in any case, gdb gets a console Ctrl-Break and the rest of the
script prints what it finds on the halted target.

    python tools/gdb_halt_on_deaf.py --elf build/app/X.elf --script tools/deaf_dump.gdb \
        --board <board address> --seconds 1800 --out deaf.txt

The P&E server must already be running (it resets the target on start, which
is fine: the failure is reproduced under the debugger, not preserved).
"""
import argparse, os, signal, socket, subprocess, sys, time

GDB = r"C:\NXP\S32DS.3.6.10\S32DS\tools\gdb-arm\arm32-eabi\bin\arm-none-eabi-gdb.exe"

ap = argparse.ArgumentParser()
ap.add_argument("--elf", required=True)
ap.add_argument("--script", required=True)
ap.add_argument("--board", required=True)
ap.add_argument("--seconds", type=int, default=1800)
ap.add_argument("--period", type=float, default=2.0)
ap.add_argument("--misses", type=int, default=6)
ap.add_argument("--grace", type=float, default=20.0, help="seconds after start before polling counts")
ap.add_argument("--gdb", default=GDB)
ap.add_argument("--out", default=None)
args = ap.parse_args()

out = open(args.out, "w") if args.out else sys.stdout

def board_answers():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.settimeout(1.0)
    try:
        s.sendto(b"stats", (args.board, 9)); s.recv(2000); return True
    except OSError:
        return False
    finally:
        s.close()

p = subprocess.Popen([args.gdb, "-batch", "-x", args.script, args.elf],
                     stdout=out, stderr=subprocess.STDOUT,
                     creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
t0 = time.time(); misses = 0; answered_once = False; reason = "time limit"
while time.time() - t0 < args.seconds and p.poll() is None:
    time.sleep(args.period)
    if time.time() - t0 < args.grace:
        continue
    if board_answers():
        misses = 0; answered_once = True
    else:
        misses += 1
        if answered_once and misses >= args.misses:
            reason = "board silent for %d polls" % misses
            break
if p.poll() is None:
    print("gdb_halt_on_deaf: breaking in after %.0f s (%s)" % (time.time() - t0, reason), file=out, flush=True)
    p.send_signal(signal.CTRL_BREAK_EVENT)
    try:
        p.wait(timeout=90)
    except subprocess.TimeoutExpired:
        p.kill()
        print("gdb_halt_on_deaf: gdb did not finish after the break; killed", file=out)
rc = p.returncode
print("gdb_halt_on_deaf: gdb exit %s after %.0f s" % (rc, time.time() - t0), file=out)
out.flush()
sys.exit(rc if rc is not None else 1)
