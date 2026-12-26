"""vu1_blocks.py -- second pass over the C++ that gen_vu1.py writes: straight blocks with their state in local variables.

Works on the text of one chunk function (gen_vu1.py chunkify). A block goes from a label that something jumps to up to the
next one. Every value, the cycle counter included, stays the one it was:
  - ready marks (J.vfr / J.vir / J.accr = cyc + latency) are kept only where a stall could still see them: a pair takes at
    least one cycle, so a mark is dead when the block goes on for `latency` pairs without a read of it, or when the same
    field is marked again first. All of them were stores to memory.
  - VF, ACC and VI registers are read from the state at their first use and written back before every way out of the block
    and around the pairs left to the interpreter. In memory the compiler had to reload them at each use: a store to the
    VU's data memory could alias them.
VU1_REGMEM=1 turns the pass off."""
import re

MARK = re.compile(r'J\.((?:vfr\[\d+\]\[\d+\])|(?:vir\[\d+\])|(?:accr\[\d+\])) = cyc \+ (\d+);')
READY = re.compile(r'J\.((?:vfr\[\d+\]\[\d+\])|(?:vir\[\d+\])|(?:accr\[\d+\]))')
LABEL = re.compile(r'(L_[0-9A-F]{4}):$')
GOTO = re.compile(r'goto (L_[0-9A-F]{4});')
MAXLAT = 8     # more than any latency kept in the marks (rewrite_chunk checks)
EXIT = re.compile(r'\b(?:goto|return)\b')


def drop_marks(lines):
    """lines of one block without the ready marks nobody can see"""
    events = []     # (line, kind, key, latency, position)
    pos = 0
    for i, ln in enumerate(lines):
        if '++cyc;' in ln:
            pos += ln.count('++cyc;')
        marks = {m.start(): m for m in MARK.finditer(ln)}
        if EXIT.search(ln):
            events.append((i, 'x', None, 0, pos))
        for m in READY.finditer(ln):
            if m.start() in marks:
                events.append((i, 'w', m.group(1), int(marks[m.start()].group(2)), pos))
            else:
                events.append((i, 'r', m.group(1), 0, pos))
    events.append((len(lines), 'x', None, 0, pos))
    dead = {}
    for a, (i, kind, key, lat, p) in enumerate(events):
        if kind != 'w':
            continue
        live = False
        for b in range(a + 1, len(events)):
            _, k2, key2, _, p2 = events[b]
            if p2 - p >= lat:
                break
            if k2 == 'x' or (k2 == 'r' and key2 == key):
                live = True
                break
            if k2 == 'w' and key2 == key:
                break
        if not live:
            dead.setdefault(i, set()).add(key)
    # The end of a program waits for what is still on its way. MAXLAT pairs into the block that can only be a mark of the
    # block itself, less than its latency back: read those instead of the ready times of all registers.
    drain = {}
    for a, (i, kind, _, _, p) in enumerate(events[:-1]):
        if kind == 'x' and 'drainCycles(J, cyc);' in lines[i] and p >= MAXLAT:
            keys = []
            for j, k2, key2, lat2, p2 in events[:a]:
                if k2 == 'w' and p - p2 < lat2 and key2 not in dead.get(j, ()) and key2 not in keys:
                    keys.append(key2)
            drain[i] = 'drainPend(J, cyc);' + ''.join(' stallTo(J, cyc, J.%s);' % k for k in keys)
    out = []
    for i, ln in enumerate(lines):
        if i in drain:
            ln = ln.replace('drainCycles(J, cyc);', drain[i])
        if i in dead:
            ln = MARK.sub(lambda m: '' if m.group(1) in dead[i] else m.group(0), ln)
            if not ln.strip():
                continue
            ln = re.sub(r'(?<=\S) {2,}', ' ', ln).rstrip()
        out.append(ln)
    return out


# reads and writes of registers, in the order they show up in a line
TOKEN = re.compile(r'''
    (?P<setvf>storeVF<(?P<svd>\d+)>\(J,\ (?P<svr>\d+),\ )
  | (?P<setacc>storeACC<(?P<sad>\d+)>\(J,\ )
  | (?P<bclane>_mm_set1_ps\(vfLane\(J,(?P<blr>\d+),(?P<blc>\d+)\)\))
  | (?P<lane>vfLane\(J,(?P<lr>\d+),(?P<lc>\d+)\))
  | (?P<bits>std::memcpy\(&w_,\ &J\.st\.vf\[(?P<br>\d+)\]\[(?P<bc>\d+)\],\ 4\);)
  | (?P<clip>clipFlags\(J,\ (?P<ca>\d+),\ (?P<cb>\d+)\))
  | (?P<efu>\b(?P<eop>opESADD|opERSADD|opELENG|opERLENG|opESUM)\(J,\ cyc,\ (?P<er>\d+)\))
  | (?P<nv>\bNV\(J,(?P<nr>\d+)\))
  | (?P<nacc>\bNACC\(J\))
  | (?P<v>\bV\(J,(?P<vr>\d+)\))
  | (?P<acc>\bACC\(J\))
  | (?P<rb>\brb\(J,\ ?(?P<rr>\d+)\))
  | (?P<viw>J\.st\.vi\[(?P<iw>\d+)\]\ =(?!=))
  | (?P<vi>J\.st\.vi\[(?P<ir>\d+)\])
  | (?P<qw>\bqw\(J,)
''', re.X)


class Regs:
    def __init__(self):
        self.valid, self.dirty, self.used = set(), set(), set()

    def name(self, k):
        return 'va' if k == 'a' else k

    def load(self, k):
        if k == 'a':
            return 'va = _mm_loadu_ps(J.st.acc);'
        return ('%s = _mm_loadu_ps(J.st.vf[%s]);' if k[0] == 'v' else '%s = J.st.vi[%s];') % (k, k[1:])

    def store(self, k):
        if k == 'a':
            return '_mm_storeu_ps(J.st.acc, va);'
        return ('_mm_storeu_ps(J.st.vf[%s], %s);' if k[0] == 'v' else 'J.st.vi[%s] = %s;') % (k[1:], k)

    def flush(self):
        out = [self.store(k) for k in sorted(self.dirty)]
        self.dirty = set()
        return out


def localize(lines):
    """lines of one block with the registers in local variables"""
    R = Regs()
    out = []
    for ln in lines:
        ind = ln[:len(ln) - len(ln.lstrip())]
        pre = []

        def rd(k):
            R.used.add(k)
            if k not in R.valid:
                R.valid.add(k)
                pre.append(R.load(k))
            return R.name(k)

        def wr(k, full):
            if full:
                R.used.add(k)
                R.valid.add(k)
            else:
                rd(k)
            R.dirty.add(k)
            return R.name(k)

        if 'jitSlowPair' in ln:
            st = R.flush()
            if st:
                out.append(ind + ' '.join(st))
            out.append(ln)
            R.valid = set()
            continue

        def sub(m):
            g = m.groupdict()
            # the value of an assignment is read before the register changes
            value = ln[m.end():ln.index(';', m.end())] if (g['setvf'] or g['viw']) else ''
            if g['setvf'] and re.search(r'\bN?V\(J,%s\)|vfLane\(J,%s,' % (g['svr'], g['svr']), value):
                rd('v' + g['svr'])
            if g['viw'] and re.search(r'J\.st\.vi\[%s\]' % g['iw'], value):
                rd('i' + g['iw'])
            if g['setvf']:
                if g['svr'] == '0':
                    return m.group(0)
                return 'setV<%s>(%s, ' % (g['svd'], wr('v' + g['svr'], g['svd'] == '15'))
            if g['setacc']:
                return 'setV<%s>(%s, ' % (g['sad'], wr('a', g['sad'] == '15'))
            if g['bclane']:
                return 'bc<%s>(%s)' % (g['blc'], rd('v' + g['blr']))
            if g['lane']:
                return 'laneOf<%s>(%s)' % (g['lc'], rd('v' + g['lr']))
            if g['bits']:
                return 'w_ = laneBits<%s>(%s);' % (g['bc'], rd('v' + g['br']))
            if g['clip']:
                a, b = rd('v' + g['ca']), rd('v' + g['cb'])
                return 'clipFlagsV(%s, %s)' % (a, b)
            if g['efu']:
                k = 'v' + g['er']
                if k in R.dirty:
                    pre.append(R.store(k))
                return m.group(0)
            if g['nv']:
                return 'normOp(%s)' % rd('v' + g['nr'])
            if g['nacc']:
                return 'normOp(%s)' % rd('a')
            if g['v']:
                return rd('v' + g['vr'])
            if g['acc']:
                return rd('a')
            if g['rb']:
                return 'rbv(J, %s, %s)' % (g['rr'], '0' if g['rr'] == '0' else rd('i' + g['rr']))
            if g['viw']:
                assert g['iw'] != '0', ln
                return wr('i' + g['iw'], True) + ' ='
            if g['vi']:
                return '0' if g['ir'] == '0' else rd('i' + g['ir'])
            return 'qwv(data_, mask_,'
        # a register written and read in one line (LQI: VF from VI, then VI) is read first in the text as well
        had = set(R.dirty)
        new = TOKEN.sub(sub, ln)
        if EXIT.search(ln):
            assert R.dirty == had, ln       # an exit line only reads
            st = R.flush()
            if pre:
                out.append(ind + ' '.join(pre))
            if st:
                out.append(ind + ' '.join(st))
            out.append(new)
            continue
        if pre:
            out.append(ind + ' '.join(pre))
        out.append(new)
    st = R.flush()
    if st and not (out and re.search(r'(?:goto \w+;|return \w+;)(?: \})?$', out[-1].strip()) and not out[-1].strip().startswith('if')):
        out.append('    ' + ' '.join(st))
    return out, R.used


def rewrite_chunk(lines):
    """lines of a chunk function, from its signature to its closing brace"""
    k = next(i for i, ln in enumerate(lines) if ln.startswith('    default: cycIO = cyc;'))
    head, body, tail = lines[:k + 2], lines[k + 2:-1], lines[-1:]
    assert all(int(m.group(2)) < MAXLAT for ln in lines for m in MARK.finditer(ln))
    refs = set()
    for ln in lines:
        refs.update(GOTO.findall(ln))
    blocks = [[None, []]]
    for ln in body:
        m = LABEL.match(ln)
        if m:
            if m.group(1) in refs:
                blocks.append([ln, []])
            continue
        blocks[-1][1].append(ln)
    out = [ln for ln in head]
    at = out.index('    goto cdispatch;')
    out[at:at] = ['    uint8_t *const data_ = J.data;', '    const uint32_t mask_ = J.dataMask;', '    (void)data_; (void)mask_;']
    for label, code in blocks:
        if label:
            out.append(label)
        if not code:
            if label:
                out.append('    ;')
            continue
        code, used = localize(drop_marks(code))
        vs = sorted((k for k in used if k[0] in 'va'), key=lambda k: (k == 'a', len(k), k))
        vi = sorted((k for k in used if k[0] == 'i'), key=lambda k: (len(k), k))
        out.append('    {')
        if vs:
            out.append('    __m128 %s;' % ', '.join('va' if k == 'a' else k for k in vs))
        if vi:
            out.append('    int32_t %s;' % ', '.join(vi))
        out += code
        out.append('    }')
    return out + tail


def rewrite(code):
    lines = code.split('\n')
    out, i = [], 0
    while i < len(lines):
        if lines[i].startswith('static int ') and '&cycIO' in lines[i]:
            j = lines.index('}', i)
            out += rewrite_chunk(lines[i:j + 1])
            i = j + 1
        else:
            out.append(lines[i])
            i += 1
    return '\n'.join(out)
