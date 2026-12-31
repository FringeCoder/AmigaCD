#!/usr/bin/env python3
"""Host test for armuae's bridge mode: hand-assembled ROMs, run by the ARM
binary itself under qemu-arm, on a plain file standing in for the bridge.

    [ARMUAE_BIN=armcpu-jit] [ARMUAE_RUNNER=qemu-arm] python3 test_armuae.py

The file (-d) holds armcpu_bridge's registers at 0x080000, the 16 MB window at
0x200000 and the 2 MB chip RAM shadow at 0x1200000. The ROMs turn the 68020's
instruction cache on, so what is checked is the JIT as well as the memory map.
Each check matches one of tools/armcpu/test_armcpu.py's, and the two have to
agree: Main starts whichever of the two is installed.
"""
import mmap, os, re, struct, subprocess, sys, tempfile, time
from concurrent.futures import ThreadPoolExecutor

exe = os.environ.get("ARMUAE_BIN") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "armcpu-jit")
runner = os.environ.get("ARMUAE_RUNNER", "qemu-arm").split()
WIN, SHD, SIZE = 0x200000, 0x1200000, 0x1400000
tmp = tempfile.TemporaryDirectory()

def w(*words):
    return b"".join(struct.pack(">H", x) for x in words)

VEC   = struct.pack(">II", 0x00080000, 0x00F80008)
CACHE = w(0x7009, 0x4E7B, 0x0002)                     # moveq #9,d0; movec d0,cacr
OVL   = w(0x13FC, 0x0003, 0x00BF, 0xE201,             # move.b #3,$BFE201
          0x13FC, 0x0000, 0x00BF, 0xE001)             # move.b #0,$BFE001
HALT  = w(0x60FE)                                     # bra.s *
def getb(src, dst): return w(0x1039, src >> 16, src & 0xFFFF, 0x13C0, dst >> 16, dst & 0xFFFF)
def config(base):   return w(0x13FC, 0x0000, 0x00E8, 0x004A, 0x13FC, base >> 16, 0x00E8, 0x0048)

class Run:
    def __init__(self, name, code, *opts, seconds="1.5", status=0x100, magic=0x41435055, preset=(), during=None):
        rom = os.path.join(tmp.name, name + ".rom")
        dev = os.path.join(tmp.name, name + ".dev")
        with open(rom, "wb") as f: f.write(code + bytes(0x80000 - len(code)))
        with open(dev, "wb") as f: f.truncate(SIZE)
        self.f = open(dev, "r+b")
        self.mm = mmap.mmap(self.f.fileno(), SIZE)
        struct.pack_into("<I", self.mm, 0x80000, magic)
        struct.pack_into("<I", self.mm, 0x8000C, status)
        for a, data in preset: self.mm[WIN + a:WIN + a + len(data)] = data
        p = subprocess.Popen(runner + [exe, "-b", "-d", dev, "-r", rom, "-C", "68020", "-j", "1024",
                             "-t", seconds, *opts], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.during = during(self) if during else None
        out, err = p.communicate(timeout=120)
        self.r = subprocess.CompletedProcess(p.args, p.returncode, out, err)
        self.out = self.r.stdout + self.r.stderr
    def at(self, a, n, base=WIN): return bytes(self.mm[base + a:base + a + n])
    def ctrl(self): return struct.unpack_from("<I", self.mm, 0x80004)[0]

overlay = (VEC + CACHE +
    w(0x2239, 0x0000, 0x0000, 0x23C1, 0x0000, 0x0300) +   # $0 -> $300 (the ROM)
    w(0x33FC, 0x1234, 0x0000, 0x0110) +                   # move.w #$1234,$110
    OVL +
    w(0x33FC, 0x5678, 0x0000, 0x0000) +                   # move.w #$5678,$0
    w(0x3039, 0x0000, 0x0000, 0x33C0, 0x0000, 0x0200) +   # $0 -> $200
    w(0x13FC, 0x00FD, 0x00BF, 0xE001) +                   # move.b #$FD,$BFE001, as the CD32 ROM does
    w(0x3039, 0x0000, 0x0000, 0x33C0, 0x0000, 0x0210) +   # $0 -> $210
    w(0x4E70) +                                           # reset
    w(0x2439, 0x0000, 0x0004, 0x23C2, 0x0000, 0x0400) +   # $4 -> $400 (the ROM again)
    HALT)

# level 6 stays up: its handler at $1000 counts at $2000 and never clears it
irq = (VEC + CACHE + OVL +
    w(0x23FC, 0x0000, 0x1000, 0x0000, 0x0078) +
    w(0x23FC, 0x5279, 0x0000, 0x0000, 0x1000) +           # $1000: addq.w #1,$2000
    w(0x23FC, 0x2000, 0x4E73, 0x0000, 0x1004) +           #        rte
    w(0x46FC, 0x2000) + HALT)

# the same handler and a CPU that sleeps; wake_ms() raises the level while it does
wake = (VEC + CACHE + OVL +
    w(0x23FC, 0x0000, 0x1000, 0x0000, 0x0078) +
    w(0x23FC, 0x5279, 0x0000, 0x0000, 0x1000) +           # $1000: addq.w #1,$2000
    w(0x23FC, 0x2000, 0x4E73, 0x0000, 0x1004) +           #        rte
    w(0x4E72, 0x2000, 0x60FA))                            # stop #$2000; bra

board = (VEC + CACHE + OVL +
    getb(0xE80000, 0x300) + getb(0xE80002, 0x301) + getb(0xE80004, 0x302) + getb(0xE80006, 0x303) +
    config(0x200000) +
    w(0x33FC, 0xBEEF, 0x0020, 0x0000) +                   # move.w #$BEEF,$200000
    w(0x3239, 0x0020, 0x0000, 0x33C1, 0x0000, 0x0304) +   # read it back -> $304
    getb(0xE80000, 0x306) +                               # the bus's now
    w(0x4E70) +                                           # reset: the board is back
    getb(0xE80000, 0x307) + HALT)

# A MemHeader at the board's base, as AddMemList writes it, then a loop in
# fast RAM's first page: 100000 adds, which end up at $300.
def header(base):
    b = base >> 16
    return (VEC + CACHE + OVL + config(base) +
    w(0x13FC, 0x000A, b, 0x0008) +                        # ln_Type NT_MEMORY
    w(0x13FC, 0x0000, b, 0x0009) +                        # ln_Pri 0
    w(0x33FC, 0x0005, b, 0x000E) +                        # mh_Attributes
    getb(base + 9, 0x320) +                               # what Enqueue would read
    w(0x23FC, 0x0000, 0x0400, b, 0x0000) +                # ln_Succ: linked
    w(0x223C, 0x0001, 0x86A0) +                           # move.l #100000,d1
    w(0x52B9, b, 0x0040, 0x5381, 0x66F6) +                # addq.l #1,base+$40; subq.l #1,d1; bne
    w(0x2039, b, 0x0040, 0x23C0, 0x0000, 0x0300) +
    getb(base + 8, 0x321) + HALT)

slow = (VEC + CACHE + OVL + w(0x33FC, 0xBEEF, 0x00C0, 0x0000, 0x3239, 0x00C0, 0x0000, 0x33C1, 0x0000, 0x0304) +
    w(0x33FC, 0xCAFE, 0x00C8, 0x0000) + HALT)             # $C80000: past 512 KB, the bus

ext = VEC + CACHE + OVL + w(0x2039, 0x00E0, 0x0000, 0x23C0, 0x0000, 0x0300) + HALT

# a long at an odd word address of the I/O space, both ways, next to an even one
odd = (VEC + CACHE + OVL +
    w(0x23FC, 0x1122, 0x3344, 0x00DA, 0x0002) +           # move.l #$11223344,$DA0002
    w(0x2039, 0x00DA, 0x0002, 0x23C0, 0x0000, 0x0300) +   # read back -> $300
    w(0x23FC, 0x5566, 0x7788, 0x00DA, 0x0008) +
    w(0x2039, 0x00DA, 0x0008, 0x23C0, 0x0000, 0x0304) + HALT)

# BSR and RTS for ever, with the stack in chip RAM
bsr = VEC + CACHE + OVL + w(0x5280, 0x6102, 0x60FA, 0x4E75)   # addq.l #1,d0; bsr.s sub; bra.s; sub: rts

# how long a sleeping CPU takes to see an interrupt, in ms: the 5th fastest of 25,
# as on a busy machine this process and qemu wait for their turn as well
def wake_ms(run):
    count = lambda: run.at(0x2000, 2)
    level = lambda n: struct.pack_into("<I", run.mm, 0x8000C, 0x100 | n)
    took, end = [], time.monotonic() + 20
    while len(took) < 25 and time.monotonic() < end:
        level(0); time.sleep(0.03)
        was, t = count(), time.monotonic()
        level(6)
        while count() == was and time.monotonic() < t + 0.5: pass
        took.append((time.monotonic() - t) * 1000)
    level(0)
    return sorted(took)[len(took) // 5]

jobs = {
    "overlay": (overlay, "-q"), "irq": (irq, "-q"), "wake": (wake, "-q"), "board": (board,), "none": (board, "-F", "0", "-q"),
    "two": (board, "-F", "2", "-q"), "behind": (header(0x200000), "-B", "-q"), "first": (header(0x200000), "-P", "-q"),
    "plain": (header(0x200000), "-q"), "moved": (header(0x400000), "-B", "-F", "4", "-q"),
    "slow": (slow, "-S", "512", "-q"), "ext": (ext, "-E", "-q"), "noshadow": (overlay, "-n", "-q"), "odd": (odd, "-q"), "bsr": (bsr,),
    "not68000": (overlay, "-q"), "nomagic": (overlay, "-q"),
}
extra = {"bsr": dict(seconds="3.5"), "irq": dict(status=0x106), "wake": dict(seconds="6", during=wake_ms), "not68000": dict(status=0), "nomagic": dict(magic=0),
         "ext": dict(preset=((0xE00000, b"\x11\x14\x4E\xF9"),))}
with ThreadPoolExecutor(os.cpu_count() or 2) as pool:
    R = dict(zip(jobs, pool.map(lambda n: Run(n, *jobs[n], **extra.get(n, {})), jobs)))

checks = {}
for n in ("overlay", "noshadow"):
    o = R[n]
    checks.update({
        n + ": read of $0 is the ROM": o.at(0x300, 4) == b"\x00\x08\x00\x00",
        n + ": a word write lands big-endian": o.at(0x110, 2) == b"\x12\x34",
        n + ": off, $0 is chip RAM": o.at(0, 2) == b"\x56\x78" and o.at(0x200, 2) == b"\x56\x78",
        n + ": PA0 high again leaves it off": o.at(0x210, 2) == b"\x56\x78",
        n + ": RESET puts it back": o.at(0x400, 4) == b"\x00\xF8\x00\x08",
        n + ": the bus given back": o.ctrl() == 0 and o.r.returncode == 0 and "bus given back" in o.out,
    })
b = R["board"]
taken = struct.unpack(">H", R["irq"].at(0x2000, 2))[0]
wake = R["wake"].during
faults = [int(n) for n in re.findall(r"(\d+) stores from compiled code", R["bsr"].out)]
checks.update({
    "a stopped CPU sees an interrupt at once (%.2f ms)" % wake: wake < 6,
    "BSR's push is not compiled as a direct store over and over (%s faults)" % faults: bool(faults) and max(faults) < 50,
    "the shadow has what chip RAM has": R["overlay"].at(0, 0x1000) == R["overlay"].at(0, 0x1000, SHD),
    "a level that stays up is taken again (%d times)" % taken: taken > 100,
    "board: er_Type and er_Product nibbles": b.at(0x300, 4) == b"\xE0\x00\xF0\xE0",
    "board: a write at its base reads back": b.at(0x304, 2) == b"\xBE\xEF",
    "board: its memory never reaches the bus": b.at(0x200000, 2) == b"\0\0",
    "board: configured, $E80000 is the bus's": b.at(0x306, 1) == b"\0",
    "board: RESET puts it back": b.at(0x307, 1) == b"\xE0",
    "board: reported at $200000": "fast RAM, 8 MB, at 200000" in b.out,
    "-F 0: no board, $200000 is the bus's": R["none"].at(0x300, 1) == b"\0" and R["none"].at(0x200000, 2) == b"\xBE\xEF",
    "-F 2: er_Type E6": R["two"].at(0x300, 2) == b"\xE0\x60",
    "-B: ln_Pri -20": R["behind"].at(0x320, 2) == b"\xEC\x0A",
    "-P: ln_Pri 5": R["first"].at(0x320, 2) == b"\x05\x0A",
    "neither: ln_Pri as written": R["plain"].at(0x320, 2) == b"\x00\x0A",
    "a board at $400000": R["moved"].at(0x320, 2) == b"\xEC\x0A",
    "100000 adds in the board's first page": all(R[n].at(0x300, 4) == b"\x00\x01\x86\xA0" for n in ("behind", "first", "plain", "moved")),
    "-S 512: slow RAM in ARM memory, the bus after it": R["slow"].at(0x304, 2) == b"\xBE\xEF" and
        R["slow"].at(0xC00000, 2) == b"\0\0" and R["slow"].at(0xC80000, 2) == b"\xCA\xFE",
    "-E: the extended ROM, from its copy": R["ext"].at(0x300, 4) == b"\x11\x14\x4E\xF9",
    "I/O longs at odd and even word addresses": R["odd"].at(0xDA0000, 12) == b"\0\0\x11\x22\x33\x44\0\0\x55\x66\x77\x88" and
        R["odd"].at(0x300, 8) == b"\x11\x22\x33\x44\x55\x66\x77\x88",
    "refuses a CPU that is not a 68000": R["not68000"].r.returncode == 1 and "not set to 68000" in R["not68000"].out,
    "refuses a core without the bridge": R["nomagic"].r.returncode == 1 and "no armcpu_bridge" in R["nomagic"].out,
})
for name, good in checks.items():
    print(("ok   " if good else "FAIL ") + name)
ok = all(checks.values())
if not ok:
    for n, r in R.items(): print("--- %s (exit %d)\n%s" % (n, r.r.returncode, r.out[-1500:]))
print("RUN:", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
