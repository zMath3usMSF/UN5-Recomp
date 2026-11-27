"""Scan recompiled UN5 functions (asm comments) for per-frame input-repeat patterns.

P1 pad readers: lw rX, -0x3F4($gp) followed (within 16 insns, same rX or rX+port*0x78) by a load at
   0x80/0xF8 (held P1/P2), 0x8C/0x104 (repeat P1/P2), 0x84/0xFC (trigger).
P2 copiers: the loaded pad word stored into an object field (sw rY, off(base)) -> object fields.
P3 countdown: lbu/lhu/lw r, off(b); [blez/beqz r]; addiu r, r, -1; sb/sh/sw r, off(b) (field decremented per call)
   plus a reload "addiu rN, $zero, IMM; sb/sh/sw rN, off(..)" of the same offset anywhere in the same file group.
Usage: padscan.py <dir> [<dir>...]
"""
import os, re, sys, collections

INS = re.compile(r"^\s*// 0x([0-9a-f]+): 0x[0-9a-f]+\s+(\S+)\s*(.*)$")
FN = re.compile(r"_0x([0-9a-f]+)\.cpp$")


def load(dirs):
    funcs = {}
    for d in dirs:
        for f in os.listdir(d):
            m = FN.search(f)
            if not m or not f.endswith(".cpp"):
                continue
            ins = []
            with open(os.path.join(d, f), errors="replace") as fh:
                for line in fh:
                    mm = INS.match(line)
                    if mm:
                        ops = [o.strip() for o in mm.group(3).split(",")] if mm.group(3) else []
                        ins.append((int(mm.group(1), 16), mm.group(2), ops))
            if ins:
                funcs[(d, f)] = ins
    return funcs


def memop(op):
    m = re.match(r"(-?0x[0-9A-Fa-f]+|-?\d+)\((\$\w+)\)", op)
    if not m:
        return None
    return int(m.group(1), 16) if "x" in m.group(1) else int(m.group(1)), m.group(2)


PADOFF = {0x80: "held1", 0xF8: "held2", 0x8C: "rep1", 0x104: "rep2", 0x84: "trg1", 0xFC: "trg2"}


def main():
    funcs = load(sys.argv[1:])
    readers = collections.defaultdict(list)
    copies = collections.defaultdict(list)
    for key, ins in funcs.items():
        for i, (a, mn, ops) in enumerate(ins):
            if mn == "lw" and len(ops) == 2 and ops[1] == "-0x3F4($gp)":
                regs = {ops[0]}
                loaded = {}
                for a2, mn2, ops2 in ins[i + 1:i + 17]:
                    if mn2 in ("addu", "daddu") and len(ops2) == 3 and (ops2[1] in regs or ops2[2] in regs):
                        regs.add(ops2[0])
                        continue
                    if mn2 == "lw" and len(ops2) == 2:
                        mo = memop(ops2[1])
                        if mo and mo[1] in regs and mo[0] in PADOFF:
                            readers[key].append((a2, PADOFF[mo[0]]))
                            loaded[ops2[0]] = PADOFF[mo[0]]
                            continue
                    if mn2 in ("sw",) and len(ops2) == 2 and ops2[0] in loaded:
                        mo = memop(ops2[1])
                        if mo:
                            copies[key].append((a2, loaded[ops2[0]], mo[0]))
                    if ops2 and ops2[0] in regs and mn2 not in ("sw", "sb", "sh", "beq", "bne", "beqz", "bnez"):
                        regs.discard(ops2[0])
    print("== P1 pad readers (held/repeat only)")
    for key in sorted(readers, key=lambda k: k[1]):
        kinds = sorted({k for _, k in readers[key]})
        if any(k.startswith(("held", "rep")) for k in kinds):
            print("  %-40s %s" % (key[1], " ".join(kinds)))
    print("== P2 pad copiers (pad word -> object field)")
    for key in sorted(copies, key=lambda k: k[1]):
        print("  %-40s %s" % (key[1], " ".join("%s->+0x%X" % (k, o) for _, k, o in copies[key])))

    # P3: countdown fields in functions that read pad or are in a pad copier's neighbourhood
    print("== P3 countdown-by-1 fields with small immediate reloads (same file group, base offset)")
    dec = collections.defaultdict(set)    # (dir, off, width) -> functions decrementing
    rel = collections.defaultdict(set)    # (dir, off, width) -> (func, imm)
    for key, ins in funcs.items():
        d = key[0]
        for i in range(len(ins) - 3):
            a, mn, ops = ins[i]
            if mn in ("lbu", "lb", "lhu", "lh", "lw") and len(ops) == 2:
                mo = memop(ops[1])
                if not mo or mo[1] in ("$sp", "$gp"):
                    continue
                for j in range(i + 1, min(i + 5, len(ins) - 1)):
                    a2, mn2, ops2 = ins[j]
                    if mn2 == "addiu" and len(ops2) == 3 and ops2[1] == ops[0] and ops2[2] in ("-0x1", "-1"):
                        for a3, mn3, ops3 in ins[j + 1:j + 4]:
                            if mn3 in ("sb", "sh", "sw") and len(ops3) == 2 and ops3[0] == ops2[0]:
                                mo3 = memop(ops3[1])
                                if mo3 and mo3[0] == mo[0]:
                                    dec[(d, mo[0], mn3)].add(key[1])
                        break
            if mn == "addiu" and len(ops) == 3 and ops[1] == "$zero":
                try:
                    imm = int(ops[2], 16) if "x" in ops[2] else int(ops[2])
                except ValueError:
                    continue
                if not 2 <= imm <= 60:
                    continue
                for a2, mn2, ops2 in ins[i + 1:i + 4]:
                    if mn2 in ("sb", "sh", "sw") and len(ops2) == 2 and ops2[0] == ops[0]:
                        mo = memop(ops2[1])
                        if mo and mo[1] not in ("$sp", "$gp"):
                            rel[(d, mo[0], mn2)].add((key[1], imm, a2))
    padfuncs = {k[1] for k in readers} | {k[1] for k in copies}
    for k in sorted(dec, key=lambda k: (k[0], k[1])):
        if k not in rel:
            continue
        print("  %s +0x%X %s: dec in %s; reload %s" % (os.path.basename(k[0]), k[1], k[2], ",".join(sorted(dec[k]))[:200],
              ",".join("%s=%d@%x" % (f[4:13] if f.startswith("FUN_") else f[:20], imm, a) for f, imm, a in sorted(rel[k]))[:300]))


if __name__ == "__main__" and not os.environ.get("P4"):
    main()


def p4(dirs):
    """Pad-reading functions (any of held/rep/trg, direct) that also count a field down by 1 or up by 1 vs immediate."""
    funcs = load(dirs)
    for key, ins in sorted(funcs.items(), key=lambda kv: (kv[0][0], kv[0][1])):
        pad = set()
        for i, (a, mn, ops) in enumerate(ins):
            if mn == "lw" and len(ops) == 2 and ops[1] == "-0x3F4($gp)":
                for a2, mn2, ops2 in ins[i + 1:i + 17]:
                    if mn2 == "lw" and len(ops2) == 2:
                        mo = memop(ops2[1])
                        if mo and mo[0] in PADOFF:
                            pad.add(PADOFF[mo[0]])
        if not pad:
            continue
        cnt = []
        for i in range(len(ins) - 2):
            a, mn, ops = ins[i]
            if mn in ("lbu", "lb", "lhu", "lh", "lw") and len(ops) == 2:
                mo = memop(ops[1])
                if not mo or mo[1] in ("$sp", "$gp"):
                    continue
                for a2, mn2, ops2 in ins[i + 1:i + 5]:
                    if mn2 == "addiu" and len(ops2) == 3 and ops2[1] == ops[0] and ops2[2] in ("-0x1", "0x1"):
                        for a3, mn3, ops3 in ins[ins.index((a2, mn2, ops2)) + 1:ins.index((a2, mn2, ops2)) + 4]:
                            if mn3 in ("sb", "sh", "sw") and len(ops3) == 2 and ops3[0] == ops2[0]:
                                mo3 = memop(ops3[1])
                                if mo3 and mo3[0] == mo[0] and mo3[1] == mo[1]:
                                    cnt.append("%s+0x%X%s@%x" % (mn3, mo[0], "--" if ops2[2] == "-0x1" else "++", a))
                        break
        print("%-6s %-32s %-28s %s" % (os.path.basename(key[0]), key[1], ",".join(sorted(pad)), " ".join(cnt)))


if __name__ == "__main__" and os.environ.get("P4"):
    p4(sys.argv[1:])
