#!/usr/bin/env python3
"""Check transwaves.c against the real VFX OS code, run in a 68000 emulator.

- transwaves: the loop registers set at C07B8A for every transwave, key zone
  and position, against `transwaves -t`
- other waves: the key zone chosen at C0AEDA and the registers set at key-on
  (C0B1C8) for every wave and key, against `transwaves -k`
- the pitch routine at C07CE0 plays at unity when note * 256 + tuning = 0

Needs: pip install unicorn
"""
import pathlib, subprocess, sys
from unicorn import Uc, UC_ARCH_M68K, UC_MODE_BIG_ENDIAN
from unicorn.m68k_const import *

root = pathlib.Path(__file__).resolve().parent.parent
hi = (root / "vfx-v210b/vfx210b-h.bin").read_bytes()
lo = (root / "vfx-v210b/vfx210b-l.bin").read_bytes()
rom = bytearray(x for pair in zip(hi, lo) for x in pair)
word = lambda a: int.from_bytes(rom[a - 0xC00000:a - 0xC00000 + 2], "big")

records = {}
for wave in range(109):
    a, zone = 0xC12CEC + word(0xC14A4A + 2 * wave), 0
    while True:
        records[wave, zone] = a
        if rom[a - 0xC00000 + 5] >= 127:
            break
        a, zone = a + 14, zone + 1

# A-line traps here only change the interrupt mask; replace them with NOPs.
for a in range(0xC07B8A, 0xC07CE0, 2):
    if word(a) == 0xA000:
        rom[a - 0xC00000:a - 0xC00000 + 2] = b"\x4e\x71"

uc = Uc(UC_ARCH_M68K, UC_MODE_BIG_ENDIAN)
uc.ctl_set_cpu_model(UC_CPU_M68K_M68000)          # the default is a ColdFire
uc.mem_map(0xC00000, 0x20000); uc.mem_write(0xC00000, bytes(rom))
uc.mem_map(0x200000, 0x1000)                      # OTIS registers, as plain RAM
uc.mem_map(0x0, 0x10000)                          # work RAM
uc.mem_map(0xFFFF0000, 0x10000)                   # upper RAM, reached by short addresses
VOICE, PROG, MODSRC, OTIS = 0x1000, 0x2000, 0x3000, 0x200000
UNSET = 0xFFFFFFFF

def run(record, pos):
    uc.mem_write(VOICE, bytes(0x100)); uc.mem_write(PROG, bytes(0x100)); uc.mem_write(OTIS, bytes(0x20))
    uc.mem_write(OTIS + 4, UNSET.to_bytes(4, "big"))
    uc.mem_write(VOICE + 0x1A, record.to_bytes(4, "big"))
    uc.mem_write(VOICE + 0xA4, MODSRC.to_bytes(2, "big"))
    uc.mem_write(VOICE + 0xA6, b"\xff")           # no previous index
    uc.mem_write(PROG + 0x9A, bytes([pos]))       # transwave position, modulation = 0
    for reg, v in ((UC_M68K_REG_A3, PROG), (UC_M68K_REG_A4, VOICE), (UC_M68K_REG_A6, OTIS),
                   (UC_M68K_REG_A7, 0x8000), (UC_M68K_REG_D6, 0)):
        uc.reg_write(reg, v)
    uc.emu_start(0xC07B8A, 0xC07CE0, count=1000)
    assert uc.reg_read(UC_M68K_REG_PC) == 0xC07CE0
    rd = lambda a: int.from_bytes(uc.mem_read(a, 4), "big")
    start, end = rd(OTIS + 4), rd(OTIS + 8)
    if rom[record - 0xC00000 + 9] == 0x80:        # the end was already set at key-on
        end = int.from_bytes(rom[record - 0xC00000 + 10:record - 0xC00000 + 14], "big")
    elif start == UNSET:                               # start update deferred to the loop IRQ
        start = rd(VOICE + 0x1E)
    return start, end

def execute(begin, end, **regs):
    base = dict(A3=PROG, A4=VOICE, A6=OTIS, A7=0x8000, D6=0) | regs
    for reg, v in base.items():
        uc.reg_write(globals()["UC_M68K_REG_" + reg], v)
    uc.emu_start(begin, end, count=1000)
    assert uc.reg_read(UC_M68K_REG_PC) == end

def key_on(wave, key, wave_class):
    for block in (VOICE, PROG):
        uc.mem_write(block, bytes(0x100))
    uc.mem_write(OTIS, bytes(0x20))
    uc.mem_write(0xFFFF84AC, bytes([key, 0]))
    uc.mem_write(PROG + 0x94, bytes([wave]))
    uc.mem_write(PROG + 0x96, bytes([wave_class << 4]))
    execute(0xC0AEDA, 0xC0AF10)                   # find the key zone record
    execute(0xC0B1C8, 0xC0B374)                   # set the registers
    rd = lambda a: int.from_bytes(uc.mem_read(a, 4), "big")
    control = int.from_bytes(uc.mem_read(OTIS, 2), "big")
    return rd(OTIS + 0x14) & ~0x1FF, rd(OTIS + 4), rd(OTIS + 8), control

exe = sys.argv[1] if len(sys.argv) > 1 else str(root / "transwaves")
def dump(option):
    out = subprocess.run([exe, "-r", str(root), option], check=True, capture_output=True, text=True).stdout
    return [line.split() for line in out.splitlines()]

failed = False
def report(what, results):
    global failed
    bad = [r for r in results if r[1] != r[2]]
    for where, ours, theirs in bad[:5]:
        print("MISMATCH", where, "tool", [hex(v) for v in ours], "OS", [hex(v) for v in theirs])
    print(f"{what}: {len(results)} checked, {len(bad)} mismatches")
    failed |= bool(bad) or not results

report("transwave positions", [
    ((w, z, p), (int(s, 16), int(e, 16)), run(records[int(w), int(z)], int(p)))
    for w, z, p, s, e in dump("-t")])
# class 0 is a sampled sound, 7 a waveform; the OS uses separate code for them
report("wave and key combinations", [
    ((w, k, c), tuple(int(v, 16) for v in regs), key_on(int(w), int(k), c))
    for w, k, *regs in dump("-k") for c in (0, 7)])

def frequency(pitch):
    uc.mem_write(0xFFFF84FA, (pitch & 0xFFFF).to_bytes(2, "big"))
    execute(0xC07CE0, 0xC07D3A)
    return int.from_bytes(uc.mem_read(OTIS + 2, 2), "big")
report("pitches", [(p, (want,), (frequency(p),)) for p, want in ((0, 1024), (3072, 2048), (-3072, 512))])
sys.exit(failed)
