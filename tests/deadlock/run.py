#!/usr/bin/env python3
"""
Two-CPU bare-metal tests of cray-sim's test-and-set waits and deadlock interrupt. Each program runs
single-threaded and multi-threaded (--threads) and must end with EXIT 0; its header lists the other
exit codes. A run that hangs (a deadlock interrupt that never comes) fails at the timeout.

CPU 0 starts in monitor mode with interrupts (IMM), cluster 1, and moves its exchange area to 0x1000. It
writes CPU 1's boot package to words 0-15 and starts it with SIPI; CPU 1 runs in user mode with its
exchange area at 0x1100, where a monitor-mode handler package waits.

    python3 tests/deadlock/run.py [NAME ...] [--cray-sim PATH] [--timeout SEC] [--repeat N]

jasm/ is a copy of cray-ng's tools/jasm (jasm.py, jrun.py and the encoding table), so these run from
this repository alone.
"""

import argparse
import glob
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
JRUN = os.path.join(HERE, "jasm", "jrun.py")
CRAY_SIM = os.path.join(HERE, "..", "..", "simulator", "_bin", "linux_release", "cray_sim")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("names", nargs="*", help="programs to run (default: all)")
    ap.add_argument("--cray-sim", default=CRAY_SIM, help="cray_sim binary (default: this checkout's linux_release build)")
    ap.add_argument("--timeout", type=float, default=20)
    ap.add_argument("--repeat", type=int, default=1, help="runs per program and threading mode")
    args = ap.parse_args()
    progs = sorted(glob.glob(os.path.join(HERE, "*.s")))
    if args.names:
        progs = [p for p in progs if os.path.splitext(os.path.basename(p))[0] in args.names]
    failed = 0
    work = tempfile.mkdtemp(prefix="deadlock_")
    try:
        for prog in progs:
            name = os.path.splitext(os.path.basename(prog))[0]
            for threads in (False, True):
                codes = []
                for _ in range(args.repeat):
                    cmd = [sys.executable, JRUN, prog, "--cpus", "2", "--monitor", "--mode", "2", "--cluster", "1",
                           "--log-level", "Interrupt", "--timeout", str(args.timeout), "--work", work]
                    if threads:
                        cmd.append("--threads")
                    cmd += ["--cray-sim", os.path.abspath(args.cray_sim)]
                    r = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
                    codes.append(r.returncode if "EXIT" in r.stderr else "hang/error")
                ok = all(c == 0 for c in codes)
                failed += not ok
                mode = "threads" if threads else "single "
                print(f"{'PASS' if ok else 'FAIL'}  {name:20} {mode}  exits: {' '.join(str(c) for c in codes)}")
    finally:
        shutil.rmtree(work)
    print("ALL PASS" if not failed else f"{failed} FAILED")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
