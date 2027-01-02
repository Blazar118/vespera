# -*- coding: utf-8 -*-
# For each call site that feeds 0x2819E0 (the shared pool allocator), locate the
# enclosing function and recover printable strings it references, so we can tell
# which subsystem owns that pool. Pure static analysis, no emulator needed.
import struct

ELF = r"D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera\build\tmp\_slps204.elf"
OFF, VA, FS = 0x1000, 0x100000, 0x33AF30
b = open(ELF, "rb").read()

SITES = [
    (0x265118, 0x368DA8), (0x265160, 0x368DC0), (0x267E90, 0x368DD8),
    (0x268940, 0x368DF0), (0x269540, 0x368E08), (0x273BF0, 0x368E48),
    (0x2755C8, 0x368E60), (0x286378, 0x3690A8), (0x287098, 0x3690C0),
    (0x288290, 0x3691D8), (0x28AA88, 0x3691F0), (0x28B980, 0x369208),
    (0x28EDC8, 0x369220), (0x28EE10, 0x369238),
]


def word(a):
    f = a - VA + OFF
    if f < 0 or f + 4 > len(b):
        return 0
    return struct.unpack_from("<I", b, f)[0]


def cstr(a, n=48):
    f = a - VA + OFF
    if f < 0 or f >= len(b):
        return ""
    out = []
    for i in range(n):
        c = b[f + i]
        if c == 0:
            break
        if 0x20 <= c < 0x7F:
            out.append(chr(c))
        else:
            return ""
    return "".join(out)


def prologue_start(a, back=0x1200):
    """Walk backwards for the classic `addiu sp,sp,-N` frame setup."""
    x = a - 4
    while x > a - back:
        w = word(x)
        if (w >> 26) == 0x09:
            rs = (w >> 21) & 0x1F
            rt = (w >> 16) & 0x1F
            imm = w & 0xFFFF
            if rs == 0x1D and rt == 0x1D and imm & 0x8000:
                return x
        x -= 4
    return None


def sx(v):
    return v - 0x10000 if v & 0x8000 else v


def referenced_strings(start, end, limit=6):
    """Decode lui/addiu (and lui/ori) pairs that build data addresses."""
    found = []
    regs = {}
    a = start
    while a < end:
        w = word(a)
        o = w >> 26
        rs = (w >> 21) & 0x1F
        rt = (w >> 16) & 0x1F
        imm = w & 0xFFFF
        if o == 0x0F:
            regs[rt] = imm << 16
        elif o == 0x09 and rs in regs:
            v = (regs[rs] + sx(imm)) & 0xFFFFFFFF
            s = cstr(v)
            if len(s) >= 4:
                found.append((a, v, s))
            regs.pop(rt, None)
        elif o == 0x0D and rs in regs:
            v = regs[rs] | imm
            s = cstr(v)
            if len(s) >= 4:
                found.append((a, v, s))
            regs.pop(rt, None)
        else:
            if rt:
                regs.pop(rt, None)
        a += 4
    return found[:limit]


for site, desc in SITES:
    p = prologue_start(site)
    if p is None:
        print("0x%08X desc=0x%08X  (prologue not found, scanning -0x400)" % (site, desc))
        p = site - 0x400
    refs = referenced_strings(p, site + 0x400)
    print("0x%08X desc=0x%08X  func=0x%08X" % (site, desc, p))
    for addr, v, s in refs:
        print("    @0x%08X -> 0x%08X  %r" % (addr, v, s))
    print()
