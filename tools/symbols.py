#!/usr/bin/env python3
"""Build the guest symbol table for the host's intercepts from the user's main.dol.

The names come from the unending-occlusion decomp's map for the USA disc
(config/GEDE01/symbols.txt, CC0). On a USA DOL they are used as they are. On
any other build (the PAL GEDP01 disc) each function is carried over by
following the shift between the two builds, which changes only slowly: a USA
function lands where the shifted address starts a function, ends one with
blr/b/rfi at its size, and the next two functions agree.

usage: symbols.py <symbols.txt> <main.dol> <out-dir>
writes <out-dir>/sdk_symbols.inc (named functions, address-sorted) and
<out-dir>/symbols.tsv (name, USA address, address in this DOL)
"""
import collections
import os
import re
import struct
import sys

USA_DOL_SIZE = 3156384
SYMBOL_RE = re.compile(
    r"^(\S+)\s*=\s*\.text:0x([0-9A-Fa-f]+);.*type:function size:0x([0-9A-Fa-f]+)")
UNNAMED_RE = re.compile(r"^(fn|func|lbl|sub|FUN)_[0-9A-Fa-f]+$")


def read_text_words(dol):
    offs = struct.unpack(">18I", dol[0:72])
    addrs = struct.unpack(">18I", dol[72:144])
    sizes = struct.unpack(">18I", dol[144:216])
    words = {}
    for o, b, s in zip(offs[:7], addrs[:7], sizes[:7]):
        for i in range(0, s, 4):
            words[b + i] = struct.unpack(">I", dol[o + i:o + i + 4])[0]
    return words


def is_end(w):
    return w in (0x4E800020, 0x4C000064) or ((w >> 26) == 18 and not (w & 1))


def track(usa, words):
    def boundary(a):
        p, w = words.get(a - 4), words.get(a)
        return w is not None and w != 0 and (p is None or p == 0 or is_end(p))

    def fits(a, s):
        end = a + s
        return (boundary(a) and end - 4 in words and is_end(words[end - 4])
                and (end not in words or words[end] == 0 or boundary(end)))

    shift, out = 0, []
    for i, (a, s, n) in enumerate(usa):
        def score(d):
            if not fits(a + d, s):
                return 0
            return 1 + sum(1 for j in (1, 2)
                           if i + j < len(usa) and fits(usa[i + j][0] + d, usa[i + j][1]))
        best = shift if score(shift) >= 2 else None
        step = 4
        while best is None and step < 0x2000:
            for d in (shift + step, shift - step):
                if score(d) == 3:
                    best = d
                    break
            step += 4
        if best is not None:
            shift = best
            out.append((n, a, a + best))
    return out


def masked(w):
    """An instruction with the fields that differ between builds cleared."""
    op = w >> 26
    if op == 18:  # b, bl
        return w & 0xFC000003
    if op == 16:  # bc
        return w & 0xFFFF0003
    ra = (w >> 16) & 31
    if op in (14, 15, 24, 25):  # addi, lis, ori, oris: data addresses
        return w & 0xFFFF0000
    if 32 <= op <= 55 and ra in (0, 2, 13):  # loads/stores off r0 (with lis), r2, r13
        return w & 0xFFFF0000
    return w


SIG_HEAD = 8


def sig_hash(ws):
    """FNV-1a, 64-bit, over the 32-bit words (edprep computes the same)."""
    h = 0xCBF29CE484222325
    for w in ws:
        h = ((h ^ w) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return f"{h:016x}"


def function_hashes(words, addr, size, short=False):
    """(head, full) hashes; a short function (2-7 words, short=True) has no
    head, only its full hash, too common to place on its own."""
    n = size // 4
    if n < (2 if short else SIG_HEAD) or any(addr + 4 * i not in words for i in range(n)):
        return None
    ws = [masked(words[addr + 4 * i]) for i in range(n)]
    return (sig_hash(ws[:SIG_HEAD]) if n >= SIG_HEAD else "-"), sig_hash(ws)


def read_signatures(sigs_path):
    sigs = {}
    if os.path.exists(sigs_path):
        for line in open(sigs_path):
            if line.startswith("#"):
                continue
            name, size, head, full = line.split()
            sigs[name] = (int(size, 16), head, full)
    return sigs


def by_signature(usa, words, placed, sigs):
    """Functions placed where their signature (config/GEDE01/signatures.txt,
    tools/mksigs.py) matches once."""
    heads = collections.defaultdict(list)
    for name, (size, head, full) in sigs.items():
        if name not in placed and head != "-":
            heads[head].append((name, size, full))
    hits = collections.defaultdict(list)
    for a in sorted(words):
        if a + 4 * SIG_HEAD - 4 not in words:
            continue
        head = sig_hash([masked(words[a + 4 * i]) for i in range(SIG_HEAD)])
        for name, size, full in heads.get(head, ()):
            h = function_hashes(words, a, size)
            if h is not None and h[1] == full:
                hits[name].append(a)
    taken = set(p for _n, _a, p in placed.values())
    out = []
    for a, _s, n in usa:
        at = hits.get(n, [])
        if len(at) == 1 and at[0] not in taken:
            out.append((n, a, at[0]))
            taken.add(at[0])
    return out


def fill_gaps(usa, mapped):
    """Functions not placed between two that are, the same distance apart
    here as in the USA build: at the same offsets between them."""
    at = {n: p for n, _a, p in mapped}
    out = []
    prev = None  # (usa address, address here) of the last placed function
    run = []
    for a, _s, n in usa:
        if n in at:
            if prev is not None and run and at[n] - prev[1] == a - prev[0]:
                out.extend((m, b, prev[1] + (b - prev[0])) for b, m in run)
            prev, run = (a, at[n]), []
        else:
            run.append((a, n))
    return out


def place_short(usa, words, mapped, sigs):
    """Short functions (no head signature) beside a placed one: where the USA
    distance from the placed function before (or after) them lands on their
    signature."""
    at = {n: p for n, _a, p in mapped}
    taken = set(at.values())
    order = [(a, n) for a, _s, n in usa]
    out = []
    for i, (a, n) in enumerate(order):
        if n in at or n not in sigs or sigs[n][1] != "-":
            continue
        size, _head, full = sigs[n]
        for step in (-1, 1):
            j = i + step
            while 0 <= j < len(order) and order[j][1] not in at:
                j += step
            if not 0 <= j < len(order):
                continue
            here = at[order[j][1]] + (a - order[j][0])
            h = function_hashes(words, here, size, short=True)
            if here not in taken and h is not None and h[1] == full:
                out.append((n, a, here))
                at[n] = here
                taken.add(here)
                break
    return out


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    symbols_path, dol_path, out_dir = sys.argv[1:]
    dol = open(dol_path, "rb").read()
    usa = sorted((int(m.group(2), 16), int(m.group(3), 16), m.group(1))
                 for m in map(SYMBOL_RE.match, open(symbols_path)) if m)

    if len(dol) == USA_DOL_SIZE:
        mapped = [(n, a, a) for a, _s, n in usa]
    else:
        words = read_text_words(dol)
        mapped = track(usa, words)
        # A build too different for tracking (the Japanese and Korean discs,
        # under three quarters placed; the European disc tracks 84%), where
        # tracking also goes wrong: signatures first, tracking's places only
        # where a signature confirms them, then the short functions between
        # placed ones.
        sigs = read_signatures(os.path.join(os.path.dirname(symbols_path), "signatures.txt"))
        if sigs and len(mapped) < 0.75 * len(usa):
            found = by_signature(usa, words, {}, sigs)
            names = {n for n, _a, _p in found}
            taken = {p for _n, _a, p in found}
            confirmed = []
            for n, a, p in mapped:
                if n in names or p in taken or n not in sigs:
                    continue
                h = function_hashes(words, p, sigs[n][0])
                if h is not None and h[1] == sigs[n][2]:
                    confirmed.append((n, a, p))
            mapped = sorted(found + confirmed, key=lambda r: r[1])
            gaps = fill_gaps(usa, mapped)
            mapped = sorted(mapped + gaps, key=lambda r: r[1])
            short = place_short(usa, words, mapped, sigs)
            mapped = sorted(mapped + short, key=lambda r: r[1])
            print(f"symbols.py: {len(found)} placed by signature, {len(confirmed)} more by tracking "
                  f"(signature agrees), {len(gaps)} between placed ones, {len(short)} short ones beside them")

    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, "symbols.tsv"), "w") as f:
        for n, a, p in mapped:
            f.write(f"{n}\t{a:08x}\t{p:08x}\n")

    seen, named = set(), []
    for n, _a, p in mapped:
        if UNNAMED_RE.match(n) or n in seen:
            continue
        seen.add(n)
        named.append((p, n))
    named.sort()
    with open(os.path.join(out_dir, "sdk_symbols.inc"), "w") as f:
        f.write("// Generated by tools/symbols.py from the user's main.dol -- do not edit.\n")
        f.write(f"// {len(named)} named functions of {len(usa)} in the decomp map.\n\n")
        for p, n in named:
            f.write(f'    {{ 0x{p:08X}u, "{n}" }},\n')

    shifts = collections.Counter(p - a for _n, a, p in mapped)
    print(f"symbols.py: {len(mapped)}/{len(usa)} functions placed, "
          f"{len(named)} named, {len(shifts)} distinct shifts")


if __name__ == "__main__":
    main()
