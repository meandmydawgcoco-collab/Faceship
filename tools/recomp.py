#!/usr/bin/env python3
"""
recomp.py - translates Super Mario Galaxy 2's PowerPC code (main.dol) into C++.

Usage:
    python tools/recomp.py <path to main.dol> <output folder>

What it does, in plain English:
  1. Reads main.dol, the file holding the game's program code.
  2. Reads config/SB4E01/symbols.txt (from the open Garigari project, CC0) to
     learn where every one of the game's ~50,000 functions starts and ends.
  3. Turns each PowerPC instruction into one or two lines of C++ that do the
     same thing to the pretend CPU in runtime/ppc.h.
  4. Writes the result as many .cpp files plus a lookup table, ready to compile.

Nothing generated here may be shared: it is derived from your copy of the game.
"""
import os, re, struct, sys, hashlib, bisect, collections

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXPECTED_SHA1 = "7d79810889824edd01c4ff02624713060a69818c"   # SB4E01 rev 0 main.dol
FUNCS_PER_FILE = 400

# ------------------------------------------------------------------ DOL loading
class Dol:
    def __init__(self, data):
        off  = struct.unpack(">18I", data[0:72])
        addr = struct.unpack(">18I", data[72:144])
        size = struct.unpack(">18I", data[144:216])
        self.sections = []   # (addr, bytes, is_text)
        for i in range(18):
            if size[i]:
                self.sections.append((addr[i], data[off[i]:off[i] + size[i]], i < 7))
        self.bss_addr, self.bss_size, self.entry = struct.unpack(">3I", data[216:228])

    def word(self, a):
        for base, blob, _ in self.sections:
            if base <= a < base + len(blob):
                return struct.unpack(">I", blob[a - base:a - base + 4])[0]
        return None

    def in_text(self, a):
        return any(t and base <= a < base + len(blob) for base, blob, t in self.sections)

def load_functions(path):
    rx = re.compile(r"^(\S+) = (\.init|\.text):0x([0-9A-Fa-f]+); // type:function size:0x([0-9A-Fa-f]+)")
    funcs = {}
    for line in open(path, encoding="utf-8"):
        m = rx.match(line)
        if m:
            a, s = int(m.group(3), 16), int(m.group(4), 16)
            if s and a not in funcs:
                funcs[a] = (m.group(1), s)
    # Some compiler helpers (_savegpr_14 ... _restfpr_31) are one routine with many
    # entry points, listed as labels. Each entry point becomes its own function
    # that runs from the label to the end of the routine it sits in.
    lx = re.compile(r"^(\S+) = (\.init|\.text):0x([0-9A-Fa-f]+); // type:label")
    starts = sorted(funcs)
    for line in open(path, encoding="utf-8"):
        m = lx.match(line)
        if not m: continue
        a = int(m.group(3), 16)
        if a in funcs: continue
        i = bisect.bisect_right(starts, a) - 1
        if i >= 0:
            s = starts[i]
            end = s + funcs[s][1]
            if a < end:
                funcs[a] = (m.group(1), end - a)
    return funcs

# ------------------------------------------------------------------ helpers
def sext(v, bits):
    m = 1 << (bits - 1)
    return (v & (m - 1)) - (v & m)

def mask32(mb, me):
    m = 0
    i = mb
    while True:
        m |= 1 << (31 - i)
        if i == me: break
        i = (i + 1) & 31
    return m

def h(v): return "0x%08Xu" % (v & 0xFFFFFFFF)

def fn(a): return "f_%08X" % a

def ra0(a): return "c->r[%d]" % a if a else "0u"

def ea_d(a, imm): return "(uint32_t)(%s + %s)" % (ra0(a), h(imm))

def ea_x(a, b): return "(uint32_t)(%s + c->r[%d])" % (ra0(a), b)

SPR_NAMES = {1: "XER", 8: "LR", 9: "CTR"}

def branch_cond(bo, bi):
    pre, conds = "", []
    if not (bo & 4):
        pre = "c->ctr--; "
        conds.append("c->ctr == 0" if bo & 2 else "c->ctr != 0")
    if not (bo & 16):
        want = (bo >> 3) & 1
        conds.append("crbit(c,%d)%s" % (bi, "" if want else " == 0"))
    return pre, (" && ".join(conds) if conds else "true")

# ------------------------------------------------------------------ the translator
class Translator:
    def __init__(self, dol, funcs):
        self.dol, self.funcs = dol, funcs
        self.starts = sorted(funcs)
        self.unknown = collections.Counter()
        # every word in the data sections that points into code: jump tables & vtables
        self.code_ptrs = set()
        for base, blob, is_text in dol.sections:
            if is_text: continue
            for i in range(0, len(blob) - 3, 4):
                v = struct.unpack(">I", blob[i:i + 4])[0]
                if v & 3 == 0 and dol.in_text(v):
                    self.code_ptrs.add(v)

    def owner(self, a):
        i = bisect.bisect_right(self.starts, a) - 1
        if i >= 0:
            s = self.starts[i]
            if a < s + self.funcs[s][1]: return s
        return None

    # jump to an address: inside this function -> goto, else -> tail call
    def jump(self, target, lo, hi, pc=None):
        if lo <= target < hi:
            if pc is not None and target <= pc:
                # loop back-edge: give pending interrupts a chance to run, like real hardware
                return "{ if (UNLIKELY(g_irqPending)) irq_poll(c); goto L_%08X; }" % target
            return "goto L_%08X;" % target
        if target in self.funcs:
            return "{ %s(c); return; }" % fn(target)
        return "{ call_indirect(c, %s); return; }" % h(target)

    def call(self, target):
        if target in self.funcs:
            return "%s(c);" % fn(target)
        return "call_indirect(c, %s);" % h(target)

    def translate(self, start):
        name, size = self.funcs[start]
        lo, hi = start, start + size
        words = [(a, self.dol.word(a)) for a in range(lo, hi, 4)]
        # pass 1: find intra-function branch targets
        labels, has_bctr = set(), False
        for a, ins in words:
            if ins is None: continue
            op = ins >> 26
            if op == 18 and not (ins & 1):
                t = (sext(ins & 0x03FFFFFC, 26) + (0 if ins & 2 else a)) & 0xFFFFFFFF
                labels.add(t)
            elif op == 16:
                t = (sext(ins & 0xFFFC, 16) + (0 if ins & 2 else a)) & 0xFFFFFFFF
                labels.add(t)
            elif op == 19 and ((ins >> 1) & 0x3FF) == 528 and not (ins & 1):
                has_bctr = True
        table = sorted(t for t in self.code_ptrs if lo <= t < hi) if has_bctr else []
        labels.update(table)
        self.table = table
        out = ["// %s" % name, "void %s(Ctx* c) {" % fn(start)]
        for a, ins in words:
            if a in labels and lo <= a < hi:
                out.append("L_%08X:" % a)
            if ins is None:
                out.append("  unimpl(c, %s, 0);" % h(a)); continue
            out.append("  " + self.ins(a, ins, lo, hi))
        out.append("}")
        return "\n".join(out)

    def ins(self, pc, ins, lo, hi):
        op = ins >> 26
        D, A, B, C = (ins >> 21) & 31, (ins >> 16) & 31, (ins >> 11) & 31, (ins >> 6) & 31
        rc = ins & 1
        simm, uimm = sext(ins & 0xFFFF, 16), ins & 0xFFFF
        r = lambda n: "c->r[%d]" % n
        f = lambda n: "c->f[%d]" % n
        rec = lambda reg: (" rc0(c, %s);" % reg) if rc else ""

        if op == 14: return "%s = %s;" % (r(D), ea_d(A, simm))                              # addi / li
        if op == 15: return "%s = %s;" % (r(D), ea_d(A, simm << 16))                        # addis / lis
        if op == 24: return "%s = %s | %s;" % (r(A), r(D), h(uimm))                         # ori
        if op == 25: return "%s = %s | %s;" % (r(A), r(D), h(uimm << 16))
        if op == 26: return "%s = %s ^ %s;" % (r(A), r(D), h(uimm))
        if op == 27: return "%s = %s ^ %s;" % (r(A), r(D), h(uimm << 16))
        if op == 28: return "%s = %s & %s; rc0(c, %s);" % (r(A), r(D), h(uimm), r(A))       # andi.
        if op == 29: return "%s = %s & %s; rc0(c, %s);" % (r(A), r(D), h(uimm << 16), r(A))
        if op == 7:  return "%s = (uint32_t)((int32_t)%s * %d);" % (r(D), r(A), simm)        # mulli
        if op == 8:                                                                          # subfic
            return "{ uint64_t t = (uint64_t)(uint32_t)~%s + %s + 1; c->xer_ca = (uint32_t)(t >> 32); %s = (uint32_t)t; }" % (r(A), h(simm), r(D))
        if op in (12, 13):                                                                   # addic(.)
            s = "{ uint64_t t = (uint64_t)%s + %s; c->xer_ca = (uint32_t)(t >> 32); %s = (uint32_t)t; }" % (r(A), h(simm), r(D))
            return s + (" rc0(c, %s);" % r(D) if op == 13 else "")
        if op == 10: return "set_crf(c, %d, cmp_u(%s, %s, c->xer_so));" % (D >> 2, r(A), h(uimm))
        if op == 11: return "set_crf(c, %d, cmp_s((int32_t)%s, %d, c->xer_so));" % (D >> 2, r(A), simm)
        if op in (20, 21, 23):
            sh, mb, me = B, (ins >> 6) & 31, (ins >> 1) & 31
            m = h(mask32(mb, me))
            amt = str(sh) if op != 23 else "(%s & 31)" % r(B)
            if op == 20: s = "%s = (rotl32(%s, %s) & %s) | (%s & ~%s);" % (r(A), r(D), amt, m, r(A), m)
            else:        s = "%s = rotl32(%s, %s) & %s;" % (r(A), r(D), amt, m)
            return s + rec(r(A))
        if op == 18:                                                                         # b / bl
            t = (sext(ins & 0x03FFFFFC, 26) + (0 if ins & 2 else pc)) & 0xFFFFFFFF
            if ins & 1: return "c->lr = %s; %s" % (h(pc + 4), self.call(t))
            return self.jump(t, lo, hi, pc)
        if op == 16:                                                                         # bc
            t = (sext(ins & 0xFFFC, 16) + (0 if ins & 2 else pc)) & 0xFFFFFFFF
            pre, cond = branch_cond(D, A)
            if ins & 1: return "%sif (%s) { c->lr = %s; %s }" % (pre, cond, h(pc + 4), self.call(t))
            return "%sif (%s) %s" % (pre, cond, self.jump(t, lo, hi, pc))
        if op == 17: return "sys_call(c, %s);" % h(pc)
        if op == 3:  return "trap_(c, %s, %d, %s, %s);" % (h(pc), D, r(A), h(simm))
        if op == 19: return self.op19(pc, ins, lo, hi)
        if op == 31: return self.op31(pc, ins)
        if op == 59: return self.op59(pc, ins)
        if op == 63: return self.op63(pc, ins)
        if op == 4:  return self.op4(pc, ins)

        # ---------------- loads & stores (D-form)
        ea = ea_d(A, simm)
        upd = lambda s: "{ uint32_t ea = %s; %s %s = ea; }" % (ea, s, r(A))
        loads = {32: "ld32(ea)", 34: "ld8(ea)", 40: "ld16(ea)", 42: "(uint32_t)(int32_t)(int16_t)ld16(ea)"}
        stores = {36: "st32", 38: "st8", 44: "st16"}
        if op in loads:     return "{ uint32_t ea = %s; %s = %s; }" % (ea, r(D), loads[op])
        if op - 1 in loads: return upd("%s = %s;" % (r(D), loads[op - 1]))
        if op in stores:    return "%s(%s, %s);" % (stores[op], ea, r(D))
        if op - 1 in stores: return upd("%s(ea, %s);" % (stores[op - 1], r(D)))
        if op == 46: return "{ uint32_t ea = %s; for (int i = %d; i < 32; i++, ea += 4) c->r[i] = ld32(ea); }" % (ea, D)
        if op == 47: return "{ uint32_t ea = %s; for (int i = %d; i < 32; i++, ea += 4) st32(ea, c->r[i]); }" % (ea, D)
        if op in (48, 49):
            s = "{ double v = u2f(ld32(%s)); %s.ps0 = v; %s.ps1 = v; }" % ("ea" if op == 49 else ea, f(D), f(D))
            return upd(s) if op == 49 else s
        if op in (50, 51):
            s = "%s.ps0 = bitsf(ld64(%s));" % (f(D), "ea" if op == 51 else ea)
            return upd(s) if op == 51 else s
        if op in (52, 53):
            s = "st32(%s, f2u((float)%s.ps0));" % ("ea" if op == 53 else ea, f(D))
            return upd(s) if op == 53 else s
        if op in (54, 55):
            s = "st64(%s, fbits(%s.ps0));" % ("ea" if op == 55 else ea, f(D))
            return upd(s) if op == 55 else s
        if op in (56, 57, 60, 61):                                                           # psq_l(u) / psq_st(u)
            d12 = sext(ins & 0xFFF, 12)
            w, i = (ins >> 15) & 1, (ins >> 12) & 7
            fnn = "psq_load" if op in (56, 57) else "psq_store"
            if op in (56, 60): return "%s(c, %s, %d, %d, &%s);" % (fnn, ea_d(A, d12), w, i, f(D))
            return "{ uint32_t ea = %s; %s(c, ea, %d, %d, &%s); %s = ea; }" % (ea_d(A, d12), fnn, w, i, f(D), r(A))
        return self.bad(pc, ins)

    def bad(self, pc, ins):
        self.unknown["op%d/%d" % (ins >> 26, (ins >> 1) & 0x3FF)] += 1
        return "unimpl(c, %s, %s);" % (h(pc), h(ins))

    # ---------------- opcode 19: branches to LR/CTR, condition-register logic
    def op19(self, pc, ins, lo, hi):
        xo = (ins >> 1) & 0x3FF
        D, A, B = (ins >> 21) & 31, (ins >> 16) & 31, (ins >> 11) & 31
        lk = ins & 1
        if xo == 16:                                                                         # bclr
            pre, cond = branch_cond(D, A)
            if lk: return "%sif (%s) { uint32_t t = c->lr; c->lr = %s; call_indirect(c, t); }" % (pre, cond, h(pc + 4))
            return "%sif (%s) return;" % (pre, cond)
        if xo == 528:                                                                        # bcctr
            pre, cond = branch_cond(D | 4, A)   # bcctr never decrements CTR
            if lk: return "if (%s) { c->lr = %s; call_indirect(c, c->ctr); }" % (cond, h(pc + 4))
            if self.table:
                cases = " ".join("case %s: goto L_%08X;" % (h(t), t) for t in self.table)
                return "if (%s) { switch (c->ctr) { %s default: call_indirect(c, c->ctr); return; } }" % (cond, cases)
            return "if (%s) { call_indirect(c, c->ctr); return; }" % cond
        ops = {257: "a & b", 129: "a & ~b", 289: "~(a ^ b)", 225: "~(a & b)", 33: "~(a | b)",
               449: "a | b", 417: "a | ~b", 193: "a ^ b"}
        if xo in ops:
            return "{ uint32_t a = crbit(c,%d), b = crbit(c,%d); set_crbit(c, %d, (%s) & 1); }" % (A, B, D, ops[xo])
        if xo == 0:   return "set_crf(c, %d, get_crf(c, %d));" % (D >> 2, A >> 2)                 # mcrf
        if xo == 150: return ";  // isync"
        if xo == 50:  return "rfi_(c); return;"
        return self.bad(pc, ins)

    # ---------------- opcode 31: integer register-register, indexed loads/stores, SPRs
    def op31(self, pc, ins):
        D, A, B = (ins >> 21) & 31, (ins >> 16) & 31, (ins >> 11) & 31
        xo, rc = (ins >> 1) & 0x3FF, ins & 1
        r = lambda n: "c->r[%d]" % n
        f = lambda n: "c->f[%d]" % n
        rec = lambda reg: (" rc0(c, %s);" % reg) if rc else ""
        xo9 = xo & 0x1FF   # arithmetic forms ignore the overflow-enable bit
        arith = {
            266: "%s = %s + %s;" % (r(D), r(A), r(B)),
            40:  "%s = %s - %s;" % (r(D), r(B), r(A)),
            235: "%s = (uint32_t)((int32_t)%s * (int32_t)%s);" % (r(D), r(A), r(B)),
            75:  "%s = (uint32_t)(((int64_t)(int32_t)%s * (int32_t)%s) >> 32);" % (r(D), r(A), r(B)),
            11:  "%s = (uint32_t)(((uint64_t)%s * %s) >> 32);" % (r(D), r(A), r(B)),
            491: "%s = divw_(%s, %s);" % (r(D), r(A), r(B)),
            459: "%s = divwu_(%s, %s);" % (r(D), r(A), r(B)),
            104: "%s = (uint32_t)(-(int32_t)%s);" % (r(D), r(A)),
        }
        carry = {   # (expression for the 64-bit sum)
            10:  "(uint64_t)%s + %s" % (r(A), r(B)),                                     # addc
            8:   "(uint64_t)(uint32_t)~%s + %s + 1" % (r(A), r(B)),                      # subfc
            138: "(uint64_t)%s + %s + c->xer_ca" % (r(A), r(B)),                         # adde
            136: "(uint64_t)(uint32_t)~%s + %s + c->xer_ca" % (r(A), r(B)),              # subfe
            202: "(uint64_t)%s + c->xer_ca" % r(A),                                      # addze
            200: "(uint64_t)(uint32_t)~%s + c->xer_ca" % r(A),                           # subfze
            234: "(uint64_t)%s + c->xer_ca + 0xFFFFFFFFu" % r(A),                        # addme
            232: "(uint64_t)(uint32_t)~%s + c->xer_ca + 0xFFFFFFFFu" % r(A),             # subfme
        }
        if xo9 in arith and (xo9 != 104 or True):
            return arith[xo9] + rec(r(D))
        if xo9 in carry:
            return "{ uint64_t t = %s; c->xer_ca = (uint32_t)(t >> 32); %s = (uint32_t)t; }%s" % (carry[xo9], r(D), rec(r(D)))
        logic = {28: "%s & %s", 60: "%s & ~%s", 444: "%s | %s", 412: "%s | ~%s", 316: "%s ^ %s",
                 476: "~(%s & %s)", 124: "~(%s | %s)", 284: "~(%s ^ %s)"}
        if xo in logic:
            return "%s = %s;%s" % (r(A), logic[xo] % (r(D), r(B)), rec(r(A)))
        if xo == 24:  return "%s = (%s & 32) ? 0u : (%s << (%s & 31));%s" % (r(A), r(B), r(D), r(B), rec(r(A)))
        if xo == 536: return "%s = (%s & 32) ? 0u : (%s >> (%s & 31));%s" % (r(A), r(B), r(D), r(B), rec(r(A)))
        if xo == 792: return "%s = sraw_(c, %s, %s);%s" % (r(A), r(D), r(B), rec(r(A)))
        if xo == 824: return "%s = sraw_(c, %s, %d);%s" % (r(A), r(D), B, rec(r(A)))         # srawi
        if xo == 26:  return "%s = cntlz32(%s);%s" % (r(A), r(D), rec(r(A)))
        if xo == 922: return "%s = (uint32_t)(int32_t)(int16_t)%s;%s" % (r(A), r(D), rec(r(A)))
        if xo == 954: return "%s = (uint32_t)(int32_t)(int8_t)%s;%s" % (r(A), r(D), rec(r(A)))
        if xo == 0:   return "set_crf(c, %d, cmp_s((int32_t)%s, (int32_t)%s, c->xer_so));" % (D >> 2, r(A), r(B))
        if xo == 32:  return "set_crf(c, %d, cmp_u(%s, %s, c->xer_so));" % (D >> 2, r(A), r(B))
        # indexed loads / stores
        ea = ea_x(A, B)
        loads = {23: "ld32(ea)", 87: "ld8(ea)", 279: "ld16(ea)", 343: "(uint32_t)(int32_t)(int16_t)ld16(ea)",
                 534: "ld32le(ea)", 790: "ld16le(ea)", 20: "ld32(ea)"}
        loadu = {55: 23, 119: 87, 311: 279, 375: 343}
        stores = {151: "st32", 215: "st8", 407: "st16", 662: "st32le", 918: "st16le"}
        storeu = {183: 151, 247: 215, 439: 407}
        if xo in loads:  return "{ uint32_t ea = %s; %s = %s; }" % (ea, r(D), loads[xo])
        if xo in loadu:  return "{ uint32_t ea = %s; %s = %s; %s = ea; }" % (ea, r(D), loads[loadu[xo]], r(A))
        if xo in stores: return "%s(%s, %s);" % (stores[xo], ea, r(D))
        if xo in storeu: return "{ uint32_t ea = %s; %s(ea, %s); %s = ea; }" % (ea, stores[storeu[xo]], r(D), r(A))
        if xo == 150: return "{ st32(%s, %s); set_crf(c, 0, 2 | c->xer_so); }" % (ea, r(D))  # stwcx. (always succeeds)
        if xo in (535, 567):
            s = "{ uint32_t ea = %s; double v = u2f(ld32(ea)); %s.ps0 = v; %s.ps1 = v;%s }" % (ea, f(D), f(D), " %s = ea;" % r(A) if xo == 567 else "")
            return s
        if xo in (599, 631): return "{ uint32_t ea = %s; %s.ps0 = bitsf(ld64(ea));%s }" % (ea, f(D), " %s = ea;" % r(A) if xo == 631 else "")
        if xo in (663, 695): return "{ uint32_t ea = %s; st32(ea, f2u((float)%s.ps0));%s }" % (ea, f(D), " %s = ea;" % r(A) if xo == 695 else "")
        if xo in (727, 759): return "{ uint32_t ea = %s; st64(ea, fbits(%s.ps0));%s }" % (ea, f(D), " %s = ea;" % r(A) if xo == 759 else "")
        if xo == 983: return "st32(%s, (uint32_t)fbits(%s.ps0));" % (ea, f(D))                   # stfiwx
        if xo == 1014: return "dcbz_(%s);" % ea
        if xo in (54, 86, 246, 278, 470, 982, 598, 854, 306): return ";  // cache/sync op"
        # special registers
        spr = ((ins >> 16) & 31) | (((ins >> 11) & 31) << 5)
        if xo == 339:
            if spr == 8:  return "%s = c->lr;" % r(D)
            if spr == 9:  return "%s = c->ctr;" % r(D)
            if spr == 1:  return "%s = (c->xer_so << 31) | (c->xer_ov << 30) | (c->xer_ca << 29) | c->xer_bc;" % r(D)
            if 912 <= spr <= 919: return "%s = c->gqr[%d];" % (r(D), spr - 912)
            return "%s = c->spr[%d];" % (r(D), spr)
        if xo == 467:
            if spr == 8:  return "c->lr = %s;" % r(D)
            if spr == 9:  return "c->ctr = %s;" % r(D)
            if spr == 1:  return "{ uint32_t v = %s; c->xer_so = v >> 31; c->xer_ov = (v >> 30) & 1; c->xer_ca = (v >> 29) & 1; c->xer_bc = v & 0x7F; }" % r(D)
            if 912 <= spr <= 919: return "c->gqr[%d] = %s;" % (spr - 912, r(D))
            return "mtspr_hook(c, %d, %s);" % (spr, r(D))
        if xo == 371: return "%s = mftb_(c, %d);" % (r(D), 1 if spr == 269 else 0)
        if xo == 19:  return "%s = c->cr;" % r(D)
        if xo == 144:
            crm = (ins >> 12) & 0xFF
            m = 0
            for i in range(8):
                if crm & (0x80 >> i): m |= 0xF << (28 - 4 * i)
            return "c->cr = (c->cr & ~%s) | (%s & %s);" % (h(m), r(D), h(m))
        if xo == 512: return "{ set_crf(c, %d, (c->xer_so << 3) | (c->xer_ov << 2) | (c->xer_ca << 1)); c->xer_so = c->xer_ov = c->xer_ca = 0; }" % (D >> 2)
        if xo == 83:  return "%s = c->msr;" % r(D)
        if xo == 146: return "c->msr = %s;" % r(D)
        if xo == 595: return "%s = c->sr[%d];" % (r(D), A & 15)
        if xo == 210: return "c->sr[%d] = %s;" % (A & 15, r(D))
        if xo == 4:   return "trap_(c, %s, %d, %s, %s);" % (h(pc), D, r(A), r(B))
        return self.bad(pc, ins)

    # ---------------- opcode 59: single-precision float math
    def op59(self, pc, ins):
        D, A, B, C = (ins >> 21) & 31, (ins >> 16) & 31, (ins >> 11) & 31, (ins >> 6) & 31
        x = (ins >> 1) & 31
        a, b, cc = "c->f[%d].ps0" % A, "c->f[%d].ps0" % B, "c->f[%d].ps0" % C
        ex = {21: "%s + %s" % (a, b), 20: "%s - %s" % (a, b), 25: "%s * %s" % (a, cc), 18: "%s / %s" % (a, b),
              29: "%s * %s + %s" % (a, cc, b), 28: "%s * %s - %s" % (a, cc, b),
              31: "-(%s * %s + %s)" % (a, cc, b), 30: "-(%s * %s - %s)" % (a, cc, b), 24: "1.0 / %s" % b}
        if x in ex:
            return "{ double v = rs(%s); c->f[%d].ps0 = v; c->f[%d].ps1 = v; }" % (ex[x], D, D)
        return self.bad(pc, ins)

    # ---------------- opcode 63: double-precision float math & FPSCR
    def op63(self, pc, ins):
        D, A, B, C = (ins >> 21) & 31, (ins >> 16) & 31, (ins >> 11) & 31, (ins >> 6) & 31
        x5, x10 = (ins >> 1) & 31, (ins >> 1) & 0x3FF
        a, b, cc = "c->f[%d].ps0" % A, "c->f[%d].ps0" % B, "c->f[%d].ps0" % C
        d = "c->f[%d].ps0" % D
        ex = {21: "%s + %s" % (a, b), 20: "%s - %s" % (a, b), 25: "%s * %s" % (a, cc), 18: "%s / %s" % (a, b),
              29: "%s * %s + %s" % (a, cc, b), 28: "%s * %s - %s" % (a, cc, b),
              31: "-(%s * %s + %s)" % (a, cc, b), 30: "-(%s * %s - %s)" % (a, cc, b),
              23: "fsel_(%s, %s, %s)" % (a, cc, b), 26: "frsqrte_(%s)" % b}
        if x5 in ex: return "%s = %s;" % (d, ex[x5])
        if x10 == 72:  return "%s = %s;" % (d, b)                                              # fmr
        if x10 == 40:  return "%s = -%s;" % (d, b)
        if x10 == 264: return "%s = std::fabs(%s);" % (d, b)
        if x10 == 136: return "%s = -std::fabs(%s);" % (d, b)
        if x10 == 12:  return "{ double v = rs(%s); c->f[%d].ps0 = v; c->f[%d].ps1 = v; }" % (b, D, D)   # frsp
        if x10 in (14, 15): return "%s = bitsf((uint64_t)fctiw_(c, %s, %s) | 0xFFF8000000000000ull);" % (d, b, "true" if x10 == 15 else "false")
        if x10 in (0, 32): return "set_crf(c, %d, fcmp(%s, %s));" % (D >> 2, a, b)
        if x10 == 583: return "%s = bitsf((uint64_t)c->fpscr);" % d
        if x10 == 711:
            fm = (ins >> 17) & 0xFF
            m = 0
            for i in range(8):
                if fm & (0x80 >> i): m |= 0xF << (28 - 4 * i)
            return "c->fpscr = (c->fpscr & ~%s) | ((uint32_t)fbits(%s) & %s);" % (h(m), b, h(m))
        if x10 == 38: return "c->fpscr |= %s;" % h(1 << (31 - D))
        if x10 == 70: return "c->fpscr &= ~%s;" % h(1 << (31 - D))
        if x10 == 134:
            sh = 28 - 4 * (D >> 2)
            return "c->fpscr = (c->fpscr & ~%s) | %s;" % (h(0xF << sh), h(((ins >> 12) & 0xF) << sh))
        if x10 == 64: return "set_crf(c, %d, (c->fpscr >> %d) & 0xF);" % (D >> 2, 28 - 4 * (A >> 2))
        return self.bad(pc, ins)

    # ---------------- opcode 4: Gekko/Broadway paired-single instructions
    def op4(self, pc, ins):
        D, A, B, C = (ins >> 21) & 31, (ins >> 16) & 31, (ins >> 11) & 31, (ins >> 6) & 31
        x5, x6, x10 = (ins >> 1) & 31, (ins >> 1) & 0x3F, (ins >> 1) & 0x3FF
        a, b, cc = ["c->f[%d]" % n for n in (A, B, C)]
        def both(e0, e1, single=True):
            w = (lambda e: "rs(%s)" % e) if single else (lambda e: e)
            return "{ double v0 = %s, v1 = %s; c->f[%d].ps0 = v0; c->f[%d].ps1 = v1; }" % (w(e0), w(e1), D, D)
        if x6 in (6, 38, 7, 39):                                                               # psq_lx / stx / lux / stux
            w, i = (ins >> 10) & 1, (ins >> 7) & 7
            fnn = "psq_load" if x6 in (6, 38) else "psq_store"
            if x6 in (6, 7): return "%s(c, %s, %d, %d, &c->f[%d]);" % (fnn, ea_x(A, B), w, i, D)
            return "{ uint32_t ea = %s; %s(c, ea, %d, %d, &c->f[%d]); c->r[%d] = ea; }" % (ea_x(A, B), fnn, w, i, D, A)
        if x10 == 72:  return both("%s.ps0" % b, "%s.ps1" % b, False)                          # ps_mr
        if x10 == 40:  return both("-%s.ps0" % b, "-%s.ps1" % b, False)
        if x10 == 264: return both("std::fabs(%s.ps0)" % b, "std::fabs(%s.ps1)" % b, False)
        if x10 == 136: return both("-std::fabs(%s.ps0)" % b, "-std::fabs(%s.ps1)" % b, False)
        merges = {528: ("ps0", "ps0"), 560: ("ps0", "ps1"), 592: ("ps1", "ps0"), 624: ("ps1", "ps1")}
        if x10 in merges:
            s0, s1 = merges[x10]
            return both("%s.%s" % (a, s0), "%s.%s" % (b, s1), False)
        if x10 in (0, 32):   return "set_crf(c, %d, fcmp(%s.ps0, %s.ps0));" % (D >> 2, a, b)
        if x10 in (64, 96):  return "set_crf(c, %d, fcmp(%s.ps1, %s.ps1));" % (D >> 2, a, b)
        if x10 == 1014:      return "dcbz_(%s);" % ea_x(A, B)                                   # dcbz_l
        ops = {
            21: ("%s.ps0 + %s.ps0" % (a, b), "%s.ps1 + %s.ps1" % (a, b)),
            20: ("%s.ps0 - %s.ps0" % (a, b), "%s.ps1 - %s.ps1" % (a, b)),
            25: ("%s.ps0 * %s.ps0" % (a, cc), "%s.ps1 * %s.ps1" % (a, cc)),
            18: ("%s.ps0 / %s.ps0" % (a, b), "%s.ps1 / %s.ps1" % (a, b)),
            29: ("%s.ps0 * %s.ps0 + %s.ps0" % (a, cc, b), "%s.ps1 * %s.ps1 + %s.ps1" % (a, cc, b)),
            28: ("%s.ps0 * %s.ps0 - %s.ps0" % (a, cc, b), "%s.ps1 * %s.ps1 - %s.ps1" % (a, cc, b)),
            31: ("-(%s.ps0 * %s.ps0 + %s.ps0)" % (a, cc, b), "-(%s.ps1 * %s.ps1 + %s.ps1)" % (a, cc, b)),
            30: ("-(%s.ps0 * %s.ps0 - %s.ps0)" % (a, cc, b), "-(%s.ps1 * %s.ps1 - %s.ps1)" % (a, cc, b)),
            12: ("%s.ps0 * %s.ps0" % (a, cc), "%s.ps1 * %s.ps0" % (a, cc)),                   # ps_muls0
            13: ("%s.ps0 * %s.ps1" % (a, cc), "%s.ps1 * %s.ps1" % (a, cc)),                   # ps_muls1
            14: ("%s.ps0 * %s.ps0 + %s.ps0" % (a, cc, b), "%s.ps1 * %s.ps0 + %s.ps1" % (a, cc, b)),
            15: ("%s.ps0 * %s.ps1 + %s.ps0" % (a, cc, b), "%s.ps1 * %s.ps1 + %s.ps1" % (a, cc, b)),
            10: ("%s.ps0 + %s.ps1" % (a, b), "%s.ps1" % cc),                                   # ps_sum0
            11: ("%s.ps0" % cc, "%s.ps0 + %s.ps1" % (a, b)),                                   # ps_sum1
            24: ("1.0 / %s.ps0" % b, "1.0 / %s.ps1" % b),                                     # ps_res
            26: ("frsqrte_(%s.ps0)" % b, "frsqrte_(%s.ps1)" % b),
            23: ("fsel_(%s.ps0, %s.ps0, %s.ps0)" % (a, cc, b), "fsel_(%s.ps1, %s.ps1, %s.ps1)" % (a, cc, b)),
        }
        if x5 in ops: return both(*ops[x5])
        return self.bad(pc, ins)

# ------------------------------------------------------------------ output helpers
class OutFile:
    """Collects text and only touches the file on disk if it changed, so the
    compiler only rebuilds what really changed."""
    def __init__(self, path): self.path, self.parts = path, []
    def write(self, text): self.parts.append(text)
    def __enter__(self): return self
    def __exit__(self, *a):
        new = "".join(self.parts)
        try:
            if open(self.path, encoding="utf-8").read() == new: return
        except OSError: pass
        open(self.path, "w", encoding="utf-8").write(new)

def load_hle(path, funcs):
    """config/SB4E01/hle.txt: functions replaced by hand-written code in runtime/hle.cpp."""
    by_name = {name: a for a, (name, _) in funcs.items()}
    out = {}
    if not os.path.exists(path): return out
    for line in open(path, encoding="utf-8"):
        name = line.split("#")[0].strip()
        if not name: continue
        if name not in by_name: sys.exit("hle.txt: no function called %s" % name)
        out[by_name[name]] = name
    return out

# ------------------------------------------------------------------ main
def main():
    if len(sys.argv) != 3:
        print(__doc__); sys.exit(1)
    dol_path, out_dir = sys.argv[1], sys.argv[2]
    data = open(dol_path, "rb").read()
    sha = hashlib.sha1(data).hexdigest()
    if sha != EXPECTED_SHA1:
        print("This main.dol is not Super Mario Galaxy 2 USA (SB4E01) revision 0.")
        print("  expected %s\n  got      %s" % (EXPECTED_SHA1, sha)); sys.exit(2)
    dol = Dol(data)
    funcs = load_functions(os.path.join(ROOT, "config", "SB4E01", "symbols.txt"))
    print("main.dol OK. %d functions in the map." % len(funcs))
    hle = load_hle(os.path.join(ROOT, "config", "SB4E01", "hle.txt"), funcs)
    print("%d functions replaced by hand-written code (hle.txt)." % len(hle))
    trace = load_hle(os.path.join(ROOT, "config", "SB4E01", "trace.txt"), funcs)
    if trace: print("%d functions traced (trace.txt)." % len(trace))
    tr = Translator(dol, funcs)
    os.makedirs(out_dir, exist_ok=True)
    starts = sorted(funcs)
    n_ins = 0
    with OutFile(os.path.join(out_dir, "funcs.h")) as hdr:
        hdr.write('#pragma once\n#include "ppc.h"\n')
        for a in starts: hdr.write("void %s(Ctx*);\n" % fn(a))
    files = []
    for i in range(0, len(starts), FUNCS_PER_FILE):
        name = "recomp_%03d.cpp" % (i // FUNCS_PER_FILE)
        files.append(name)
        with OutFile(os.path.join(out_dir, name)) as out:
            out.write('// Generated from your main.dol by tools/recomp.py. Do not share.\n#include "funcs.h"\n\n')
            for a in starts[i:i + FUNCS_PER_FILE]:
                if a in hle:
                    out.write("// %s: replaced, see runtime/hle.cpp\n\n" % hle[a])
                elif a in trace:
                    body = tr.translate(a).replace("void %s(Ctx* c) {" % fn(a), "static void %s_body(Ctx* c) {" % fn(a), 1)
                    out.write(body + "\n")
                    out.write("void trace_enter(uint32_t, const char*, Ctx*); void trace_exit(uint32_t, const char*, Ctx*);\n")
                    out.write('void %s(Ctx* c) { trace_enter(%s, "%s", c); %s_body(c); trace_exit(%s, "%s", c); }\n\n' % (fn(a), h(a), trace[a], fn(a), h(a), trace[a]))
                else:
                    out.write(tr.translate(a) + "\n\n")
                n_ins += funcs[a][1] // 4
        print("  wrote %s" % name, end="\r")
    with OutFile(os.path.join(out_dir, "hle_glue.cpp")) as g:
        g.write('// Connects replaced game functions to runtime/hle.cpp\n#include "funcs.h"\n\n')
        for a in sorted(hle):
            g.write("void HLE_%s(Ctx*);\nvoid %s(Ctx* c) { HLE_%s(c); }\n" % (hle[a], fn(a), hle[a]))
        # addresses of the replaced functions (the interpreter self-test skips them)
        g.write("\nextern const uint32_t g_hleAddrs[] = {%s 0 };\n" % "".join(" 0x%08Xu," % a for a in sorted(hle)))
    files.append("hle_glue.cpp")
    with OutFile(os.path.join(out_dir, "func_table.cpp")) as t:
        t.write('#include "funcs.h"\n#include "func_table.h"\n\nconst FuncEntry g_funcTable[] = {\n')
        for a in starts: t.write("  { %s, %s },\n" % (h(a), fn(a)))
        t.write("};\nconst unsigned g_funcCount = %d;\n" % len(starts))
    with OutFile(os.path.join(out_dir, "sources.txt")) as s:
        s.write("\n".join(files + ["func_table.cpp"]) + "\n")
    # Addresses of game variables the runtime needs (config/SB4E01/runtime_symbols.txt)
    wanted = []
    rs = os.path.join(ROOT, "config", "SB4E01", "runtime_symbols.txt")
    if os.path.exists(rs):
        wanted = [l.split("#")[0].strip() for l in open(rs, encoding="utf-8") if l.split("#")[0].strip()]
    found = {}
    sx = re.compile(r"^(\S+) = \.\w+:0x([0-9A-Fa-f]+);")
    for line in open(os.path.join(ROOT, "config", "SB4E01", "symbols.txt"), encoding="utf-8"):
        m = sx.match(line)
        if m and m.group(1) in wanted and m.group(1) not in found: found[m.group(1)] = int(m.group(2), 16)
    for w in wanted:
        if w not in found: sys.exit("runtime_symbols.txt: no symbol called %s" % w)
    with OutFile(os.path.join(out_dir, "game_symbols.h")) as gs:
        gs.write("// Addresses of game variables and functions the runtime uses.\n#pragma once\n#include <cstdint>\n")
        for w in wanted: gs.write("constexpr uint32_t SYM_%s = 0x%08Xu;\n" % (w, found[w]))
    with OutFile(os.path.join(out_dir, "dol_layout.h")) as l:
        l.write("// Where each piece of main.dol goes in memory.\n#pragma once\n")
        l.write("struct DolSection { unsigned fileOffset, addr, size; };\n")
        off = struct.unpack(">18I", data[0:72]); addr = struct.unpack(">18I", data[72:144]); size = struct.unpack(">18I", data[144:216])
        l.write("static const DolSection kDolSections[] = {\n")
        for k in range(18):
            if size[k]: l.write("  { 0x%X, 0x%08X, 0x%X },\n" % (off[k], addr[k], size[k]))
        l.write("};\nstatic const unsigned kBssAddr = 0x%08X, kBssSize = 0x%X, kEntry = 0x%08X;\n" % (dol.bss_addr, dol.bss_size, dol.entry))
    print("\nTranslated %d instructions in %d functions into %d files." % (n_ins, len(starts), len(files)))
    if tr.unknown:
        print("Instructions the translator does not handle yet (opcode/extended: count):")
        for k, v in tr.unknown.most_common(25): print("   %s: %d" % (k, v))
    else:
        print("Every instruction was recognised.")

if __name__ == "__main__":
    main()
