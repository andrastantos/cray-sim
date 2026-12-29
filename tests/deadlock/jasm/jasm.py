#!/usr/bin/env python3
"""
jasm: an assembler for J90 (and SV1) machine code that reads the syntax
cray-sim's disassembler (cray_disasm) prints, not CAL.

The instruction syntax is whatever cray_disasm prints for an encoding:
memory references in [ ], 'S1 S2+S3', 'A1 [0x100,A2]', 'J 0x10:p2', and so on.
The table of encodings (isa_table.json.gz) is generated from cray_disasm
itself by gen_table.py, so the two can't disagree.

Source format, one statement per line:

    ; comment (to the end of the line)
    label:                  defines label (parcel address of the next item)
    label:  S1 S2+S3        label and instruction on one line
    name = expr             defines a constant
    .org  expr              continue at word address expr
    .align                  pad with PASS to the next word boundary
    .word expr, ...         64-bit words (word aligned, padded with PASS first)
    .parcel expr, ...       raw 16-bit parcels (any encoding, including the
                            ones the table doesn't list)
    .space n                n zero words (word aligned)

Whitespace inside an instruction doesn't matter ('VMS1' and 'VM S1' are the
same). Numbers: decimal, 0x hex, 0o octal, 0b binary, and the parcel-address
form 0x10:p2 (= 0x10*4 + 2 parcels). Where the disassembler prints a number,
an expression may be used: + - * // % << >> & | ^ ~ and parentheses, labels
and constants.

Labels are parcel addresses. In an operand the disassembler prints as a
parcel address (jump targets), a label is used as such; in any other operand
(memory addresses, constants) a label means its word address, and must then
be word aligned. W(label) and P(label) force the word or parcel address.

When several encodings fit an instruction, the shortest is chosen, then the
one with the lowest first parcel (so fields the instruction ignores are 0).

Output: a raw image of 64-bit big-endian words from word address 0 (the
format cray-sim loads with ImageFiles or SimIopCluster KernelFileName), and
optionally a listing and a symbol file (JSON: name -> parcel address).

Usage:
    jasm.py source.s -o image.bin [-l listing.lst] [-s symbols.json] [--sv1]
"""

import argparse
import ast
import gzip
import json
import os
import re
import sys

MASK64 = (1 << 64) - 1
PASS = 0o001000
TABLE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "isa_table.json.gz")

# Numbers as the disassembler prints them (see gen_table.py), plus 0o/0b for input.
NUM_RE = re.compile(r"(?<![A-Za-z0-9_.])(-?)(0x[0-9A-Fa-f]+(?::p[0-3])?|0o[0-7]+|0b[01]+|[0-9]+\.[0-9]*|[0-9]+)")
PARCEL_LIT_RE = re.compile(r"(?<![A-Za-z0-9_.])0x([0-9A-Fa-f]+):p([0-3])")
LABEL_RE = re.compile(r"^\s*([A-Za-z_.$][A-Za-z0-9_.$]*)\s*:(?!p[0-3])")
EQU_RE = re.compile(r"^\s*([A-Za-z_.$][A-Za-z0-9_.$]*)\s*=(.*)$")


class AsmError(Exception):
    pass


def parse_num(sign, tok):
    if tok.startswith("0x") and ":p" in tok:
        w, p = tok.split(":p")
        v = int(w, 16) * 4 + int(p)
        return "parcel", (-v if sign else v) & MASK64
    if "." in tok:
        return "float", float(sign + tok)
    v = int(tok, 0) if tok[:2] in ("0x", "0o", "0b") else int(tok, 10)
    return "int", (-v if sign else v) & MASK64


def split_numbers(text):
    nums = []

    def repl(m):
        nums.append(parse_num(m.group(1), m.group(2)))
        return "@"

    return NUM_RE.sub(repl, text), nums


# ---------------------------------------------------------------------------
# Instruction table
# ---------------------------------------------------------------------------

class Entry:
    __slots__ = ("p", "n", "text", "fixed", "var", "kinds", "base")

    def __init__(self, raw, deltas):
        self.p = raw["p"]
        self.n = raw["n"]
        self.text = raw["text"]
        self.kinds = [k for k, _ in raw["nums"]]
        self.var = {int(i): deltas[d] for i, d in raw["var"].items()}
        self.fixed = [(i, k, v) for i, (k, v) in enumerate(raw["nums"]) if i not in self.var]
        # base values of the variable slots (constant parcels all zero)
        self.base = {i: raw["nums"][i][1] for i in self.var}

    def encode(self, values):
        """values: list of slot values (int or float). Returns the parcels, or None."""
        for i, k, v in self.fixed:
            if k == "float":
                if not isinstance(values[i], float) or values[i] != v:
                    return None
            elif isinstance(values[i], float) or (values[i] & MASK64) != v:
                return None
        if not self.var:
            return [self.p]
        # Solve base ^ sum(m_b * delta_b) == value over GF(2); 32 unknowns.
        slots = sorted(self.var)
        target = 0
        for n, i in enumerate(slots):
            if isinstance(values[i], float):
                return None
            target |= ((values[i] & MASK64) ^ self.base[i]) << (64 * n)
        basis = {}
        for b in range(32):
            v = 0
            for n, i in enumerate(slots):
                v |= self.var[i][b] << (64 * n)
            c = 1 << b
            while v:
                h = v.bit_length() - 1
                if h in basis:
                    bv, bc = basis[h]
                    v ^= bv
                    c ^= bc
                else:
                    basis[h] = (v, c)
                    break
        combo = 0
        while target:
            h = target.bit_length() - 1
            if h not in basis:
                return None
            bv, bc = basis[h]
            target ^= bv
            combo ^= bc
        m = 0
        for b in range(32):
            if (combo >> b) & 1:
                m |= 1 << (31 - b)
        parcels = [self.p, (m >> 16) & 0xFFFF, m & 0xFFFF]
        return parcels[:self.n]


class Isa:
    def __init__(self, machine="J90", table=TABLE):
        with gzip.open(table, "rt") as f:
            t = json.load(f)
        self.by_key = {}
        self.templates = {}   # stripped template -> regex, for the slow path
        self.reserved = set()
        for raw in t["entries"]:
            if machine not in raw["machines"]:
                continue
            e = Entry(raw, t["deltas"])
            key = e.text.replace(" ", "")
            self.by_key.setdefault(key, []).append(e)
            self.reserved.update(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", e.text))
        for cands in self.by_key.values():
            cands.sort(key=lambda e: (e.n, e.p))
        self.by_first = {}
        for key in self.by_key:
            if "@" in key:
                self.by_first.setdefault(key[0], []).append(
                    (key, re.compile("^" + "(.+?)".join(re.escape(s) for s in key.split("@")) + "$")))


# ---------------------------------------------------------------------------
# Expressions
# ---------------------------------------------------------------------------

class Unknown(Exception):
    """An expression refers to a symbol that has no value yet."""


_BINOPS = {
    ast.Add: lambda a, b: a + b, ast.Sub: lambda a, b: a - b, ast.Mult: lambda a, b: a * b,
    ast.FloorDiv: lambda a, b: a // b, ast.Mod: lambda a, b: a % b,
    ast.LShift: lambda a, b: a << b, ast.RShift: lambda a, b: a >> b,
    ast.BitAnd: lambda a, b: a & b, ast.BitOr: lambda a, b: a | b, ast.BitXor: lambda a, b: a ^ b,
}


def evaluate(text, symbols, parcel_slot, final, defined=None):
    """Evaluates an operand expression. Labels give parcel addresses in a
    parcel slot, word addresses otherwise. Before the final pass, a symbol
    that is defined somewhere in the source (in 'defined') but has no value
    yet raises Unknown; any other unknown name is an error."""
    src = PARCEL_LIT_RE.sub(lambda m: str(int(m.group(1), 16) * 4 + int(m.group(2))), text.strip())
    try:
        tree = ast.parse(src, mode="eval")
    except SyntaxError:
        raise AsmError(f"bad expression: {text!r}")

    def label_value(name, as_parcel):
        if name not in symbols:
            if final or defined is None or name not in defined:
                raise AsmError(f"undefined symbol: {name}")
            raise Unknown(name)
        kind, v = symbols[name]
        if kind == "const":
            return v
        if as_parcel:
            return v
        if v % 4:
            raise AsmError(f"label {name} (parcel address {v:#x}) is not word aligned; use P({name}) for its parcel address")
        return v // 4

    def ev(n, as_parcel):
        if isinstance(n, ast.Expression):
            return ev(n.body, as_parcel)
        if isinstance(n, ast.Constant) and isinstance(n.value, int):
            return n.value
        if isinstance(n, ast.Name):
            return label_value(n.id, as_parcel)
        if isinstance(n, ast.UnaryOp) and isinstance(n.op, ast.USub):
            return -ev(n.operand, as_parcel)
        if isinstance(n, ast.UnaryOp) and isinstance(n.op, ast.Invert):
            return ~ev(n.operand, as_parcel)
        if isinstance(n, ast.UnaryOp) and isinstance(n.op, ast.UAdd):
            return ev(n.operand, as_parcel)
        if isinstance(n, ast.BinOp) and type(n.op) in _BINOPS:
            return _BINOPS[type(n.op)](ev(n.left, as_parcel), ev(n.right, as_parcel))
        if (isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id in ("W", "P")
                and len(n.args) == 1 and not n.keywords):
            return ev(n.args[0], n.func.id == "P")
        raise AsmError(f"unsupported expression: {text!r}")

    return ev(tree, parcel_slot)


# ---------------------------------------------------------------------------
# Assembler
# ---------------------------------------------------------------------------

class Statement:
    def __init__(self, lineno, src, label, kind, body):
        self.lineno, self.src, self.label, self.kind, self.body = lineno, src, label, kind, body
        self.addr = 0          # parcel address
        self.parcels = []
        self.size = 0          # parcels, including alignment padding
        self.pad = 0


class Assembler:
    def __init__(self, isa):
        self.isa = isa

    def parse(self, lines):
        stmts = []
        for lineno, raw in enumerate(lines, 1):
            line = raw.split(";", 1)[0].rstrip()
            label = None
            m = LABEL_RE.match(line)
            if m:
                label = m.group(1)
                line = line[m.end():]
            line = line.strip()
            m = EQU_RE.match(line)
            if m:
                stmts.append(Statement(lineno, raw, label, "equ", (m.group(1), m.group(2))))
                continue
            if not line:
                if label:
                    stmts.append(Statement(lineno, raw, label, "empty", None))
                continue
            if line.startswith("."):
                d, _, rest = line.partition(" ")
                d = d.lower()
                if d not in (".org", ".align", ".word", ".parcel", ".space"):
                    raise AsmError(f"line {lineno}: unknown directive {d}")
                args = [a for a in (x.strip() for x in rest.split(",")) if a] if rest.strip() else []
                stmts.append(Statement(lineno, raw, label, d, args))
                continue
            stmts.append(Statement(lineno, raw, label, "inst", line))
        self.defined = set()
        for s in stmts:
            for name in (s.label, s.body[0] if s.kind == "equ" else None):
                if name and name in self.isa.reserved:
                    raise AsmError(f"line {s.lineno}: {name!r} is part of the instruction syntax and can't be a symbol")
                if name:
                    self.defined.add(name)
        return stmts

    def match(self, text, symbols, final):
        """Returns (entry candidates, values) or raises."""
        tmpl, nums = split_numbers(text)
        key = tmpl.replace(" ", "")
        cands = self.isa.by_key.get(key)
        if cands is not None:
            return cands, [v for _, v in nums]
        # Slow path: operands that are expressions or symbols.
        stripped = "".join(text.split())
        found = []
        errors = []
        for k, rx in self.isa.by_first.get(stripped[:1], ()):
            m = rx.match(stripped)
            if not m:
                continue
            cands = self.isa.by_key[k]
            kinds = cands[0].kinds
            try:
                vals = []
                for i, g in enumerate(m.groups()):
                    if kinds[i] == "float":
                        vals.append(float(g))
                    else:
                        vals.append(evaluate(g, symbols, kinds[i] == "parcel", final, self.defined) & MASK64)
            except Unknown:
                found.append((k, cands, None))
                continue
            except (AsmError, ValueError) as ex:
                errors.append((len(k.replace("@", "")), str(ex)))
                continue
            found.append((k, cands, vals))
        if not found and errors:
            # Report the error of the template that matched the most literal text
            raise AsmError(f"{text!r}: {max(errors)[1]}")
        if not found:
            raise AsmError(f"unknown instruction syntax: {text!r}")
        if len(found) > 1:
            raise AsmError(f"ambiguous instruction {text!r}: matches " + ", ".join(repr(k) for k, _, _ in found))
        return found[0][1], found[0][2]

    def encode_inst(self, s, symbols, final):
        cands, vals = self.match(s.body, symbols, final)
        if vals is None:
            # Value not known yet: reserve the longest form that takes a variable operand
            n = max((e.n for e in cands), default=1)
            return [PASS] * n
        for e in cands:
            p = e.encode(vals)
            if p is not None:
                return p
        raise AsmError(f"no encoding of {s.body!r} can hold these operand values: "
                       + ", ".join(hex(v) if isinstance(v, int) else str(v) for v in vals))

    def layout(self, stmts, symbols, final):
        """One pass: assigns addresses and encodings. Returns new symbol table."""
        new_syms = {}
        addr = 0
        for s in stmts:
            s.addr = addr
            s.pad = 0
            s.parcels = []
            try:
                if s.kind == "equ":
                    name, expr = s.body
                    try:
                        new_syms[name] = ("const", evaluate(expr, {**symbols, **new_syms}, False, final, self.defined))
                    except Unknown:
                        pass
                elif s.kind == ".org":
                    if len(s.body) != 1:
                        raise AsmError(".org takes one argument")
                    w = evaluate(s.body[0], {**symbols, **new_syms}, False, True)
                    if w * 4 < addr:
                        raise AsmError(f".org {w:#x} goes backwards (current word {addr // 4:#x})")
                    addr = w * 4
                    s.addr = addr
                elif s.kind in (".align", ".word", ".space"):
                    s.pad = -addr % 4
                    addr += s.pad
                    s.addr = addr
                    if s.kind == ".word":
                        for a in s.body:
                            try:
                                v = evaluate(a, {**symbols, **new_syms}, False, final, self.defined) & MASK64
                            except Unknown:
                                v = 0
                            s.parcels += [(v >> 48) & 0xFFFF, (v >> 32) & 0xFFFF, (v >> 16) & 0xFFFF, v & 0xFFFF]
                    elif s.kind == ".space":
                        n = evaluate(s.body[0], {**symbols, **new_syms}, False, True)
                        s.parcels = [0] * (4 * n)
                elif s.kind == ".parcel":
                    for a in s.body:
                        try:
                            v = evaluate(a, {**symbols, **new_syms}, False, final, self.defined)
                        except Unknown:
                            v = 0
                        if not 0 <= v <= 0xFFFF:
                            raise AsmError(f"parcel value out of range: {a}")
                        s.parcels.append(v)
                elif s.kind == "inst":
                    s.parcels = self.encode_inst(s, {**symbols, **new_syms}, final)
            except AsmError as ex:
                raise AsmError(f"line {s.lineno}: {ex}") from None
            if s.label:
                if s.label in new_syms:
                    raise AsmError(f"line {s.lineno}: {s.label} defined twice")
                new_syms[s.label] = ("label", s.addr)
            addr = s.addr + len(s.parcels)
        return new_syms

    def assemble(self, lines):
        stmts = self.parse(lines)
        symbols = {}
        for _ in range(20):
            new = self.layout(stmts, symbols, False)
            if new == symbols:
                break
            symbols = new
        else:
            raise AsmError("addresses did not settle after 20 passes")
        final = self.layout(stmts, symbols, True)
        if final != symbols:
            raise AsmError("internal error: final pass moved symbols")
        # Build the image; check for overlaps
        used = {}
        for s in stmts:
            pad_start = s.addr - s.pad
            fill = [PASS] * s.pad
            for k, v in enumerate(fill + s.parcels):
                a = pad_start + k
                if a in used:
                    raise AsmError(f"line {s.lineno}: overlaps line {used[a][0]} at parcel {a // 4:#x}:p{a % 4}")
                used[a] = (s.lineno, v)
        return stmts, symbols, used


def write_image(used, path):
    if not used:
        open(path, "wb").close()
        return
    nwords = max(used) // 4 + 1
    parcels = [0] * (nwords * 4)
    for a, (_, v) in used.items():
        parcels[a] = v
    out = bytearray()
    for v in parcels:
        out += v.to_bytes(2, "big")
    with open(path, "wb") as f:
        f.write(out)


def write_listing(stmts, path):
    with open(path, "w") as f:
        for s in stmts:
            loc = f"{s.addr // 4:#010x}:p{s.addr % 4}" if (s.parcels or s.label) else " " * 15
            if s.kind in (".word", ".space"):
                # One word per line
                chunks = [s.parcels[i:i + 4] for i in range(0, len(s.parcels), 4)] or [[]]
            else:
                chunks = [s.parcels]
            for n, c in enumerate(chunks):
                code = " ".join(f"{p:06o}" for p in c)
                if n == 0:
                    f.write(f"{loc}  {code:<27s} {s.src.rstrip()}\n")
                else:
                    a = s.addr + 4 * n
                    f.write(f"{a // 4:#010x}:p0  {code}\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("source")
    ap.add_argument("-o", "--output", required=True, help="raw image (64-bit big-endian words from address 0)")
    ap.add_argument("-l", "--listing")
    ap.add_argument("-s", "--symbols", help="JSON file: symbol -> parcel address (labels) or value (constants)")
    ap.add_argument("--sv1", action="store_true", help="accept SV1 instructions (default: J90 only)")
    args = ap.parse_args()
    try:
        isa = Isa("SV1" if args.sv1 else "J90")
        with open(args.source) as f:
            stmts, symbols, used = Assembler(isa).assemble(f.readlines())
    except AsmError as ex:
        sys.exit(f"{args.source}: {ex}")
    write_image(used, args.output)
    if args.listing:
        write_listing(stmts, args.listing)
    if args.symbols:
        with open(args.symbols, "w") as f:
            json.dump({k: v for k, (_, v) in sorted(symbols.items())}, f, indent=1)


if __name__ == "__main__":
    main()
