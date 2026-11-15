#!/usr/bin/env python3
"""cvm_find_password.py -- (dev tool) port of cvm_tool's ROFS TOC crypto; tests every ASCII string of the game's
executable as the DATA.CVM password (the right one turns the encrypted PVD sector into 'CD001')."""
import re, struct, sys, re as _re

src = open(sys.argv[1] if len(sys.argv) > 1 else '/dev/null', 'rb').read() if False else None
PRIMES = None


def load_primes(cpp):
    t = open(cpp, encoding='utf-8', errors='replace').read()
    a = t.index('int primes[] = {')
    b = t.index('};', a)
    return [int(x) for x in re.findall(r'\d+', t[a + 15:b])]


SCR = ["^03 .0 37 .4 .1 26 .2 15", "^12 .7 .5 23 00 .6 .4 31", "^.1 27 .6 12 35 .3 00 .4", "+23 .6 .0 .2 04 11 .7 35",
       "+.7 30 02 16 .4 .3 .5 21", "+.2 23 .6 07 .0 11 .4 35", "+03 .7^12 .6 .1 25 .0+34", " .7^34 .3+21 .0 .2 15^06",
       " .3^10 .6+04^32 .7 .1+25"]


def one(buf, start):
    v = start
    for b in buf:
        sb = b - 256 if b > 127 else b
        p = (PRIMES[128 + sb] * v) & 0xFFFFFFFF
        v = PRIMES[p & 0x3FF]
    return v


def hashvals(buf):
    return one(buf, 18973), one(buf, 21503), one(buf, 24001)


def putdword(v):
    v &= 0xFFFFFFFF
    return bytes([(v >> 24) & 255, (v >> 16) & 255, (v >> 8) & 255, v & 255])


def putword(v):
    return bytes([(v >> 8) & 255, v & 255])


def key_from_string(pw):
    s = 0
    n = len(pw)
    for k in range(n):
        c = pw[k] - 256 if pw[k] > 127 else pw[k]
        s = (c * (c + s)) & 0xFFFFFFFF
        for i in range(k + 1, n):
            c2 = pw[i] - 256 if pw[i] > 127 else pw[i]
            s = (s + c2) & 0xFFFFFFFF
    tmp = putdword(0x100001 * s)
    key = bytearray(8)
    for j in range(4):
        key[j * 2] = tmp[j]
        key[j * 2 + 1] = tmp[3 - j]
    buf = bytearray(key)
    p = 0
    for _ in range(4):
        h1, _, _ = hashvals(bytes(buf[p:p + 2]))
        buf[p:p + 2] = putword(h1)
        p += 2
    return bytes(buf)


def scramble(src, hsh, sc):
    dst = bytearray(8)
    p = 0
    t = '^'
    for i in range(8):
        while sc[p] == ' ':
            p += 1
        if sc[p] in '^+':
            t = sc[p]
            p += 1
        o1 = sc[p]
        o2 = sc[p + 1]
        p += 2
        b = src[int(o2)]
        if o1 != '.':
            h = hsh[int(o1)]
            b = (b ^ h) if t == '^' else (b + h) & 255
        dst[i] = b
    return bytes(dst)


def decrypt_sector(data, sec, key):
    out = bytearray(data)
    seed = key[5]
    for off in range(0, len(out), 8):
        d = putdword((sec * seed) * 0x100001)
        v1, v2, v3 = hashvals(d)
        idx = v1 % 9
        hsh = putword(v2) + putword(v3)
        lk = scramble(key, hsh, SCR[idx])
        seed = idx + off
        for i in range(8):
            out[off + i] ^= lk[i]
            seed = (seed * lk[i]) & 0xFFFFFFFF
    return bytes(out)


def main():
    global PRIMES
    cpp, elf, cvm = sys.argv[1:4]
    PRIMES = load_primes(cpp)
    f = open(cvm, 'rb')
    f.seek((3 + 16) * 0x800)
    enc = f.read(0x800)
    data = open(elf, 'rb').read()
    cands = set(m.group(0) for m in re.finditer(rb'[\x21-\x7e]{3,40}', data))
    print(len(cands), 'strings')
    for pw in cands:
        key = key_from_string(pw)
        dec = decrypt_sector(enc, 16, key)
        if dec[1:6] == b'CD001':
            print('PASSWORD:', pw.decode())
            return
    print('not found')


main()
