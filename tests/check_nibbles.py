#!/usr/bin/env python3
"""Show which U16 nibble belongs to which wave ROM. Standard library only.

In smooth passages the right low 4 bits remove the 8 bit quantisation noise, and
wrong ones add noise. Passages are chosen using the 8 bit data alone, so the
choice does not favour any mapping.
"""
import math, pathlib, sys

root = pathlib.Path(__file__).resolve().parent.parent
u14, u15, u16 = ((root / f).read_bytes() for f in ("u14.bin", "u15.bin", "u16.bin"))
N, BLOCK = len(u16), 64
hi, lo = [v >> 4 for v in u16], [v & 15 for v in u16]

def d4(x, i):
    return x[i-2] - 4*x[i-1] + 6*x[i] - 4*x[i+1] + x[i+2]

def check(name, rom, options, want):
    top = [(b - 256 if b > 127 else b) * 16 for b in rom]
    picked = []
    for s in range(BLOCK, N - 2 * BLOCK, BLOCK):
        r = range(s, s + BLOCK)
        if (sum(abs(d4(top, i)) for i in r) < 70 * BLOCK
                and sum(abs(top[i+1] - top[i]) for i in r) > 8 * BLOCK):
            picked.extend(r)
    def noise(nib, off):
        x = lambda i: top[i] + nib[i + off]
        return math.sqrt(sum((x(i-2) - 4*x(i-1) + 6*x(i) - 4*x(i+1) + x(i+2)) ** 2 for i in picked) / len(picked))
    eight = noise([8] * N, 0)
    floor = math.sqrt(max(eight ** 2 - 70 * 255 / 12, 0))   # 8 bit noise less its quantisation part
    print(f"{name}: 8 bit only {eight:.1f}, expected with the right nibble {floor:.1f}")
    res = {label: noise(nib, off) for label, nib, off in options}
    for label, v in res.items():
        print(f"    {label:24s} {v:.1f}")
    return min(res, key=res.get) == want and abs(res[want] - floor) < 2

ok = check("U14", u14, [("low nibble (MAME)", lo, 0), ("high nibble", hi, 0), ("high nibble, addr - 1", hi, -1)], "high nibble")
ok &= check("U15", u15, [("high nibble (MAME)", hi, 0), ("low nibble", lo, 0), ("low nibble, addr - 1", lo, -1)], "low nibble, addr - 1")
print("OK" if ok else "FAILED")
sys.exit(not ok)
