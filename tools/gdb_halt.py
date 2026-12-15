#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
"""
Run a gdb script whose last action before the report is a foreground
`continue`, let the target run for --seconds, then halt it with a console
Ctrl-Break (the only interrupt a Windows console process can be sent from
outside) and let the rest of the script print what it finds.

    python tools/gdb_halt.py --elf path.elf --script halt.gdb --seconds 120

The script must not contain `continue &`; a plain `continue` returns when
the interrupt lands, and the commands after it then run on a halted
target. Exit status is gdb's.
"""
import argparse, os, signal, subprocess, sys, time

GDB = r"C:\NXP\S32DS.3.6.10\S32DS\tools\gdb-arm\arm32-eabi\bin\arm-none-eabi-gdb.exe"

ap = argparse.ArgumentParser()
ap.add_argument("--elf", required=True)
ap.add_argument("--script", required=True)
ap.add_argument("--seconds", type=int, default=60)
ap.add_argument("--gdb", default=GDB)
ap.add_argument("--out", default=None)
args = ap.parse_args()

out = open(args.out, "w") if args.out else sys.stdout
p = subprocess.Popen([args.gdb, "-batch", "-x", args.script, args.elf],
                     stdout=out, stderr=subprocess.STDOUT,
                     creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
t0 = time.time()
while time.time() - t0 < args.seconds and p.poll() is None:
    time.sleep(0.5)
if p.poll() is None:
    # Ctrl-Break reaches every process in the new group: gdb, and only gdb.
    p.send_signal(signal.CTRL_BREAK_EVENT)
    try:
        p.wait(timeout=60)
    except subprocess.TimeoutExpired:
        p.kill()
        print("gdb_halt: gdb did not finish after the break; killed", file=out)
rc = p.returncode
print("gdb_halt: gdb exit %s after %.0f s" % (rc, time.time() - t0), file=out)
out.flush()
sys.exit(rc if rc is not None else 1)
