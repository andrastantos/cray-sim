#!/usr/bin/env python3
"""
jrun: runs a bare-metal program on cray-sim and extracts an instruction trace.

The program (a jasm source file, or a raw image) is loaded at word 0 by a
SimIopCluster, which then deadstarts CPU 0. jrun writes the exchange package
the CPU starts from into words 0-15, so the program must leave them free
(start with '.org 0x10' or higher). The program ends by executing 'EXIT Si'
(parcel 073i25, a cray-sim-only instruction): cray_sim then exits with the low
8 bits of Si as its status. TERMINATE (073015, also cray-sim-only, the one
UNICOS executes after a panic) stops it with status 1.

The trace has one line per executed instruction, followed by its side
effects as cray-sim logs them (register writes, memory writes, and scalar
memory reads with --reads). Vector loads and stores show a summary line and
each element's address and value (cray-sim log level VectorElements; with
--no-elements, only the summary):

    0x00000010:p0  S1 0x0000000000000005
        S1 <== 0x0000000000000005
    0x00000011:p2  [0x100,] S1
        mem 0x00000100 <== 0x0000000000000005
    0x00000011:p3  V1 [,A0,A2]
        vector load V1 base: 0x00000012 stride: 1 VL: 2
        V1[0] mem 0x00000012 --> 0x0000000000000011
        V1[1] mem 0x00000013 --> 0x0000000000000022
        V1 <== (0x0000000000000011, 0x0000000000000022, ...)

Usage:
    jrun.py prog.s [-o trace.txt] [--entry LABEL] [--monitor] [--reads]
            [--no-elements] [--mem WORDS] [--sv1] [--work DIR] [--timeout SEC]
            [--cpus N] [--threads] [--log-level LEVEL]
    jrun.py image.bin --entry-addr 0x40 ...      (raw image, entry as parcel address)
    jrun.py prog.s --work DIR --image-only       (only write DIR/image.bin, don't run)

Exit status: the program's EXIT code; 1 after TERMINATE, a timeout or an error.
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import jasm  # noqa: E402

CRAY_SIM = os.path.expanduser("~/cray-related/cray-sim/simulator/_bin/linux_release/cray_sim")


def setb(w, hi, lo, v):
    m = ((1 << (hi - lo + 1)) - 1) << lo
    return (w & ~m) | ((v << lo) & m)


def exchange_package(entry_parcel, mem_words, monitor, mode=0, cluster=0):
    """J90/SV1 exchange package (see cray-sim exchange_packet.h, Ymp* fields).
    Bit numbers here count from the LSB."""
    ep = [0] * 16
    ep[0] = setb(ep[0], 55, 32, entry_parcel)        # P
    lim = mem_words >> 10                             # limits are in 1K-word units
    ep[2] = setb(ep[2], 55, 34, lim)                  # instruction limit (base 0)
    ep[4] = setb(ep[4], 55, 34, lim)                  # data limit (base 0)
    if monitor:
        ep[6] = setb(ep[6], 32, 32, 1)                # mode: monitor (YmpModes_e::MonitorMode)
    ep[5] = setb(ep[5], 39, 32, cluster)              # CLN (YmpClusterNumber)
    ep[6] |= (mode & 0xfff) << 32                     # mode bits 11-0 (YmpModes_e), e.g. 0x400 = PS (J90) / BML (SV1)
    return ep


CONFIG = """\
MachineType       {machine}
CpuMemorySize     {mem:#x}
StartupCpuIdx     0
MultiThreaded     {threaded}
WaitOnTermination no
DefaultLogLevel   {loglevel}
EnableTimeStamp   no
LogFileName       {log}
ChannelCount      64
LogUnusedChannels no
DefaultChannel {{
}}
ClusterCount      {clusters}
CpuCount {cpus}
Cpus {{
	Default {{
		ThrowOnUnknown       yes
		ThrowOnUnimplemented yes
	}}
}}
IopClusters {{
	SimIopCluster {{
		DontTouchExchangePacket yes
		IopRevision      IOSE
		MasterCluster    Yes
		KernelFileName   {image}
		KernelPreamble   0
		I2C {{ Channel 16 }}
		C2I {{ Channel 17 }}
	}}
}}
"""

EXEC_RE = re.compile(r"CPU(\d+): XA:\S+ exec \S+ \((0x[0-9A-Fa-f]+:p[0-3])\) (.*?)\s*\|")
CHANGE_RE = re.compile(r"CPU\d+:\s+state-change (\S+) <== (.*?)\s*$")
# 'mem read|write [Vr[e] ]sym (phys) value: ...'; the Vr[e] tag marks a vector element (log level VectorElements)
MEM_RE = re.compile(r"CPU\d+:\s+mem (read|write) (V\d+\[\d+\] )?.*?\((0x[0-9A-Fa-f]+)\) value: (0x[0-9A-Fa-f]+)")
VEC_RE = re.compile(r"CPU\d+:\s+(vector (?:load|store|gather|scatter) .*?)\s*$")


def parse_log(path, reads):
    trace = []          # [(addr, text, [effects])]
    with open(path, errors="replace") as f:
        for line in f:
            m = EXEC_RE.search(line)
            if m:
                trace.append((m.group(2), " ".join(m.group(3).split()), []))
                continue
            if not trace:
                continue
            m = CHANGE_RE.search(line)
            if m:
                val = re.sub(r"\s*\(-?[0-9]+\)$", "", m.group(2))     # drop the decimal echo
                val = re.sub(r"\(\s*", "(", val)
                trace[-1][2].append(f"{m.group(1)} <== {val}")
                continue
            m = MEM_RE.search(line)
            if m:
                kind, elem, addr, val = m.groups()
                if kind == "write" or reads or elem:
                    arrow = "<==" if kind == "write" else "-->"
                    trace[-1][2].append(f"{elem or ''}mem {int(addr, 16):#010x} {arrow} {val}")
                continue
            m = VEC_RE.search(line)
            if m:
                trace[-1][2].append(" ".join(m.group(1).split()))
    return trace


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("program", help="jasm source (.s) or raw image (.bin)")
    ap.add_argument("-o", "--output", help="trace file (default: stdout)")
    ap.add_argument("--entry", default="start", help="entry label (source input; default 'start', "
                    "or the first instruction if there is no such label)")
    ap.add_argument("--entry-addr", type=lambda x: int(x, 0), help="entry parcel address (image input)")
    ap.add_argument("--monitor", action="store_true", help="start in monitor mode")
    ap.add_argument("--cluster", type=int, default=0, help="cluster number (CLN) in the exchange package")
    ap.add_argument("--mode", type=lambda x: int(x, 0), default=0,
                    help="raw mode bits 11-0 to set in the exchange package (cray-sim YmpModes_e; 0x400 = PS on the J90)")
    ap.add_argument("--reads", action="store_true", help="include scalar memory reads in the trace")
    ap.add_argument("--no-elements", action="store_true",
                    help="log at SideEffects: vector loads/stores show only a summary, not each element")
    ap.add_argument("--mem", type=lambda x: int(x, 0), default=0x100000, help="memory size in words")
    ap.add_argument("--sv1", action="store_true")
    ap.add_argument("--cpus", type=int, default=1,
                    help="CPU count (default 1). CPU 0 starts the program; the others stay in reset until an "
                    "interprocessor interrupt (SIPI) makes them exchange from their XA, 0 after reset")
    ap.add_argument("--threads", action="store_true", help="run each CPU in its own thread (cray-sim MultiThreaded)")
    ap.add_argument("--log-level", help="cray-sim log level instead of VectorElements/SideEffects, e.g. Interrupt: "
                    "no instruction trace, for programs that run long or may hang")
    ap.add_argument("--work", help="directory for the image, config and log (default: temporary)")
    ap.add_argument("--timeout", type=float, default=60)
    ap.add_argument("--cray-sim", default=CRAY_SIM)
    ap.add_argument("--image-only", action="store_true",
                    help="write the image (with its exchange package) to the work directory and stop; needs --work")
    args = ap.parse_args()
    if args.image_only and not args.work:
        sys.exit("jrun: --image-only needs --work")

    work = os.path.abspath(args.work or tempfile.mkdtemp(prefix="jrun_"))
    os.makedirs(work, exist_ok=True)
    image = os.path.join(work, "image.bin")

    if args.program.endswith(".bin"):
        if args.entry_addr is None:
            sys.exit("jrun: --entry-addr is required with an image")
        with open(args.program, "rb") as f:
            data = bytearray(f.read())
        entry = args.entry_addr
    else:
        try:
            isa = jasm.Isa("SV1" if args.sv1 else "J90")
            with open(args.program) as f:
                stmts, symbols, used = jasm.Assembler(isa).assemble(f.readlines())
        except jasm.AsmError as ex:
            sys.exit(f"{args.program}: {ex}")
        if args.entry_addr is not None:
            entry = args.entry_addr
        elif args.entry in symbols:
            entry = symbols[args.entry][1]
        else:
            insts = [s for s in stmts if s.kind == "inst"]
            if not insts:
                sys.exit("jrun: no instructions")
            entry = insts[0].addr
        if any(a < 16 * 4 for a in used):
            sys.exit("jrun: the program uses words 0-15, where the exchange package goes; start with .org 0x10")
        jasm.write_image(used, image + ".tmp")
        with open(image + ".tmp", "rb") as f:
            data = bytearray(f.read())
        jasm.write_listing(stmts, os.path.join(work, "program.lst"))

    data += bytes(max(0, 16 * 8 - len(data)))
    if any(data[:16 * 8]):
        sys.exit("jrun: the image has data in words 0-15, where the exchange package goes")
    machine = "SV1" if args.sv1 else "J90"
    for i, w in enumerate(exchange_package(entry, args.mem, args.monitor, args.mode, args.cluster)):
        data[8 * i:8 * i + 8] = w.to_bytes(8, "big")
    with open(image, "wb") as f:
        f.write(data)
    if args.image_only:
        return 0

    log = os.path.join(work, "sim.log")
    cfg = os.path.join(work, "sim.cfg")
    out = os.path.join(work, "sim.out")
    for old in (log, out):             # cray_sim appends to its output file: a stale one would give the last run's result
        if os.path.exists(old):
            os.remove(old)
    with open(cfg, "w") as f:
        f.write(CONFIG.format(machine=machine, mem=args.mem, log=log, image=image, cpus=args.cpus,
                              clusters=max(3, args.cpus + 1), threaded="yes" if args.threads else "no",
                              loglevel=args.log_level or ("SideEffects" if args.no_elements else "VectorElements")))
    try:
        subprocess.run([args.cray_sim, cfg, "-d", "-a", "-l", out], cwd=work, stdin=subprocess.DEVNULL,
                       stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT, timeout=args.timeout)
        timed_out = False
    except subprocess.TimeoutExpired:
        timed_out = True

    trace = parse_log(log, args.reads) if os.path.exists(log) else []
    lines = []
    for addr, text, effects in trace:
        lines.append(f"{addr}  {text}")
        lines += [f"    {e}" for e in effects]
    text = "\n".join(lines) + ("\n" if lines else "")
    if args.output:
        with open(args.output, "w") as f:
            f.write(text)
    else:
        sys.stdout.write(text)

    sim_out = ""
    if os.path.exists(out):
        with open(out, errors="replace") as f:
            sim_out = f.read()
    m = re.search(r"Simulation exited from sim with exit code (\d+)", sim_out)
    if m:
        print(f"jrun: EXIT {m.group(1)} after {len(trace)} instructions", file=sys.stderr)
        return int(m.group(1))
    if "Simulation terminated from sim" in sim_out:
        print(f"jrun: HOST_WR 'exit' after {len(trace)} instructions", file=sys.stderr)
        return 1
    if "Terminate instruction executed" in sim_out:
        print(f"jrun: TERMINATE (panic stop) after {len(trace)} instructions", file=sys.stderr)
        return 1
    why = "timed out" if timed_out else "stopped without reaching EXIT"
    msg = ""
    m = re.search(r"(?:Simulation (?:terminated|couldn't start) with exception|Can't read configuration file)\s*\n(.*)", sim_out)
    if m:
        msg = ": " + m.group(1).strip()
    print(f"jrun: {why}{msg} after {len(trace)} instructions (log: {log})", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
