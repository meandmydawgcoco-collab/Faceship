#!/usr/bin/env python3
"""symbolize.py - replace game addresses (8 hex digits starting with 8) in text with function names.
Usage: python tools/symbolize.py < log.txt"""
import bisect, os, re, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
rx = re.compile(r"^(\S+) = \.(?:init|text):0x([0-9A-Fa-f]+); // type:function size:0x([0-9A-Fa-f]+)")
funcs = []
for line in open(os.path.join(ROOT, "config", "SB4E01", "symbols.txt"), encoding="utf-8"):
    m = rx.match(line)
    if m: funcs.append((int(m.group(2), 16), int(m.group(3), 16), m.group(1)))
funcs.sort(); starts = [f[0] for f in funcs]
def name(a):
    i = bisect.bisect_right(starts, a) - 1
    if i >= 0 and a < funcs[i][0] + funcs[i][1]: return funcs[i][2]
    return None
def sub(m):
    n = name(int(m.group(0), 16)); return "%s(%s)" % (m.group(0), n) if n else m.group(0)
for line in sys.stdin:
    sys.stdout.write(re.sub(r"\b8[0-9A-Fa-f]{7}\b", sub, line) if "[threads]" in line else line)
