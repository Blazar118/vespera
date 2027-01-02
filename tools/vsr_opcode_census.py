# -*- coding: utf-8 -*-
# Static instruction census over the SLPS_204.20 code image.
# Used to compare the game's actual opcode/funct usage against what the
# EE interpreter implements, so an unimplemented instruction can be spotted
# before it silently corrupts registers.
import struct, collections, sys

ELF = r"D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera\build\tmp\_slps204.elf"
OFF, VA, FS = 0x1000, 0x100000, 0x33AF30
b = open(ELF, "rb").read()

NAMES = {0x01:"regimm",0x02:"j",0x03:"jal",0x04:"beq",0x05:"bne",0x06:"blez",0x07:"bgtz",
0x08:"addi",0x09:"addiu",0x0A:"slti",0x0B:"sltiu",0x0C:"andi",0x0D:"ori",0x0E:"xori",0x0F:"lui",
0x10:"cop0",0x11:"cop1",0x12:"cop2",0x13:"cop3",0x14:"beql",0x15:"bnel",0x16:"blezl",0x17:"bgtzl",
0x18:"daddi",0x19:"daddiu",0x1A:"ldl",0x1B:"ldr",0x1C:"MMI",0x1D:"op1D",0x1E:"lq",0x1F:"sq",
0x20:"lb",0x21:"lh",0x22:"lwl",0x23:"lw",0x24:"lbu",0x25:"lhu",0x26:"lwr",0x27:"lwu",0x28:"sb",
0x29:"sh",0x2A:"swl",0x2B:"sw",0x2C:"sdl",0x2D:"sdr",0x2E:"swr",0x2F:"cache",0x30:"ll",0x31:"lwc1",
0x32:"lwc2",0x33:"pref",0x34:"lld",0x35:"ldc1",0x36:"lqc2",0x37:"ld",0x38:"sc",0x39:"swc1",
0x3A:"swc2",0x3B:"swc2b",0x3C:"sqc2",0x3D:"sqc2b",0x3E:"scd",0x3F:"sd"}

SP = {0x00:"sll",0x02:"srl",0x03:"sra",0x04:"sllv",0x06:"srlv",0x07:"srav",0x08:"jr",0x09:"jalr",
0x0A:"movz",0x0B:"movn",0x0C:"syscall",0x0D:"break",0x0F:"sync",0x10:"mfhi",0x11:"mthi",0x12:"mflo",
0x13:"mtlo",0x14:"dsllv",0x16:"dsrlv",0x17:"dsrav",0x18:"mult",0x19:"multu",0x1A:"div",0x1B:"divu",
0x1C:"madd",0x1D:"maddu",0x1E:"add",0x1F:"addu",0x20:"add",0x21:"addu",0x22:"sub",0x23:"subu",
0x24:"and",0x25:"or",0x26:"xor",0x27:"nor",0x2A:"slt",0x2B:"sltu",0x2C:"dadd",0x2D:"daddu",
0x2E:"dsub",0x2F:"dsubu",0x30:"tge",0x31:"tgeu",0x32:"tlt",0x33:"tltu",0x34:"teq",0x36:"tne",
0x38:"dsll",0x3A:"dsrl",0x3B:"dsra",0x3C:"dsll32",0x3E:"dsrl32",0x3F:"dsra32"}

S2 = {0x00:"madd",0x02:"madd",0x04:"msub",0x06:"msubu",0x07:"psllh",0x08:"mthi",0x09:"mthi",
0x10:"mfhi",0x11:"mflo",0x13:"psrlh",0x1E:"madd1",0x20:"clz",0x21:"clo",0x24:"sll",0x26:"psrlw",
0x27:"psraw",0x28:"mfhi1",0x29:"mthi1",0x2A:"mflo1",0x2B:"mtlo1",0x30:"pmfhi",0x31:"pmflo",
0x34:"pdivw",0x35:"pdivbw",0x3F:"psllw"}

REG = {0x00:"bltz",0x01:"bgez",0x02:"bltzl",0x03:"bgezl",0x08:"tgei",0x09:"tgeiu",0x0A:"tlti",
0x0B:"tltiu",0x0C:"teqi",0x0E:"tnei",0x10:"bltzal",0x11:"bgezal",0x12:"bltzall",0x13:"bgezall"}

op = collections.Counter()
fn = collections.Counter()
mmi = collections.Counter()
rg = collections.Counter()
cop = collections.Counter()

end = VA + 0x260000
a = VA
while a < end:
    w = struct.unpack_from("<I", b, a - VA + OFF)[0]
    o = w >> 26
    key = NAMES.get(o, "op%02X" % o)
    op[key] += 1
    if o == 0:
        fn[SP.get(w & 0x3F, "sp%02X" % (w & 0x3F))] += 1
    elif o == 0x1C:
        mmi[S2.get(w & 0x3F, "mmi%02X" % (w & 0x3F))] += 1
    elif o == 0x01:
        rg[REG.get((w >> 16) & 0x1F, "reg%02X" % ((w >> 16) & 0x1F))] += 1
    elif o in (0x10, 0x11, 0x12):
        cop["%s_%02X rs=%02X" % (key, w & 0x3F, (w >> 21) & 0x1F)] += 1
    a += 4

print("=== top-level opcodes ===")
for k, v in op.most_common():
    print("%-10s %6d" % (k, v))
print("\n=== SPECIAL funct ===")
for k, v in fn.most_common():
    print("  %-10s %6d" % (k, v))
print("\n=== MMI funct ===")
for k, v in mmi.most_common():
    print("  %-10s %6d" % (k, v))
print("\n=== REGIMM ===")
for k, v in rg.most_common():
    print("  %-10s %6d" % (k, v))
print("\n=== COP0/1/2 (top 30) ===")
for k, v in cop.most_common(30):
    print("  %-20s %6d" % (k, v))
