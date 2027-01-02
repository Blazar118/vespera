# -*- coding: utf-8 -*-
"""Minimal PS2 (R5900) static analyser for Vespera bring-up.

Reads SLPS_204.20 straight out of a Mode2/2352 ISO, parses the ELF program
headers, and offers: raw disassembly of an address range, targeted search for
writes to a global, and search for a function-pointer slot.

Usage:
  py tools\\vsr_mips.py dis 0x27EEC0 0x27F040
  py tools\\vsr_mips.py writes 0x450540
  py tools\\vsr_mips.py find 0x27EFFC
"""
import struct
import sys

ISO_PATH = r'C:\iso\Nexus.iso'
ELF_NAME = 'SLPS_204.20'
CACHE = r'D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera\build\tmp\_slps204.elf'

REG = ['zero', 'at', 'v0', 'v1', 'a0', 'a1', 'a2', 'a3',
       't0', 't1', 't2', 't3', 't4', 't5', 't6', 't7',
       's0', 's1', 's2', 's3', 's4', 's5', 's6', 's7',
       't8', 't9', 'k0', 'k1', 'gp', 'sp', 'fp', 'ra']

SPECIAL = {0x00: 'sll', 0x02: 'srl', 0x03: 'sra', 0x04: 'sllv', 0x06: 'srlv', 0x07: 'srav',
           0x08: 'jr', 0x09: 'jalr', 0x0A: 'movz', 0x0B: 'movn', 0x0C: 'syscall', 0x0D: 'break',
           0x0F: 'sync', 0x10: 'mfhi', 0x11: 'mthi', 0x12: 'mflo', 0x13: 'mtlo',
           0x18: 'mult', 0x19: 'multu', 0x1A: 'div', 0x1B: 'divu',
           0x20: 'add', 0x21: 'addu', 0x22: 'sub', 0x23: 'subu', 0x24: 'and', 0x25: 'or',
           0x26: 'xor', 0x27: 'nor', 0x2A: 'slt', 0x2B: 'sltu',
           0x2C: 'dadd', 0x2D: 'daddu', 0x2E: 'dsub', 0x2F: 'dsubu'}

PRIMARY = {0x02: 'j', 0x03: 'jal', 0x04: 'beq', 0x05: 'bne', 0x06: 'blez', 0x07: 'bgtz',
           0x08: 'addi', 0x09: 'addiu', 0x0A: 'slti', 0x0B: 'sltiu', 0x0C: 'andi', 0x0D: 'ori',
           0x0E: 'xori', 0x0F: 'lui',
           0x10: 'cop0', 0x12: 'cop2',
           0x20: 'lb', 0x21: 'lh', 0x22: 'lwl', 0x23: 'lw', 0x24: 'lbu', 0x25: 'lhu',
           0x26: 'lwr', 0x27: 'lwu', 0x28: 'sb', 0x29: 'sh', 0x2A: 'swl', 0x2B: 'sw',
           0x2C: 'sdl', 0x2D: 'sdr', 0x2E: 'swr', 0x2F: 'cache',
           0x1F: 'sq', 0x37: 'ld', 0x3F: 'sd', 0x30: 'll', 0x31: 'lwc1',
           0x39: 'swc1', 0x3E: 'lq'}
LOADS_STORES = {'lb', 'lh', 'lwl', 'lw', 'lbu', 'lhu', 'lwr', 'lwu', 'ld', 'lq', 'll',
                'sb', 'sh', 'swl', 'sw', 'sdl', 'sdr', 'swr', 'sq', 'sd'}


def iso_read_file(iso_path, name):
    def sector(n):
        with open(iso_path, 'rb') as f:
            f.seek(n * 2352)
            raw = f.read(2352)
        if len(raw) < 2048:
            return b''
        mode = raw[15]
        if mode == 2:
            return raw[24:24 + 2048]
        return raw[16:16 + 2048]

    pvd = sector(16)
    if pvd[1:6] != b'CD001':
        raise SystemExit('not an ISO9660 image')
    root_lba = struct.unpack('<I', pvd[156 + 2:156 + 6])[0]
    root_size = struct.unpack('<I', pvd[156 + 10:156 + 14])[0]

    want = name.upper()
    stack = [(root_lba, root_size)]
    while stack:
        lba, size = stack.pop()
        data = b''.join(sector(lba + i) for i in range((size + 2047) // 2048))
        off = 0
        while off < len(data):
            rec_len = data[off]
            if rec_len == 0:
                off = (off // 2048 + 1) * 2048
                continue
            rec = data[off:off + rec_len]
            ext_lba = struct.unpack('<I', rec[2:6])[0]
            ext_size = struct.unpack('<I', rec[10:14])[0]
            flags = rec[25]
            namelen = rec[32]
            entry = rec[33:33 + namelen].decode('latin-1')
            if entry not in ('\x00', '\x01'):
                if flags & 0x02:
                    stack.append((ext_lba, ext_size))
                elif entry.upper().split(';')[0] == want:
                    nsec = (ext_size + 2047) // 2048
                    return b''.join(sector(ext_lba + i) for i in range(nsec))[:ext_size]
            off += rec_len
    raise SystemExit('file not found in image: ' + name)


class Elf:
    def __init__(self):
        import os
        if os.path.exists(CACHE):
            with open(CACHE, 'rb') as f:
                raw = f.read()
        else:
            raw = iso_read_file(ISO_PATH, ELF_NAME)
            os.makedirs(os.path.dirname(CACHE), exist_ok=True)
            with open(CACHE, 'wb') as f:
                f.write(raw)
        if raw[:4] != b'\x7fELF':
            raise SystemExit('bad ELF magic')
        end = '>' if raw[5] == 2 else '<'
        self.raw = raw
        self.entry = struct.unpack(end + 'I', raw[24:28])[0]
        phoff = struct.unpack(end + 'I', raw[28:32])[0]
        phentsize = struct.unpack(end + 'H', raw[42:44])[0]
        phnum = struct.unpack(end + 'H', raw[44:46])[0]
        self.segs = []
        for i in range(phnum):
            o = phoff + i * phentsize
            p_type = struct.unpack(end + 'I', raw[o:o + 4])[0]
            p_off, p_vaddr, p_paddr, p_filesz, p_memsz = struct.unpack(end + '5I', raw[o + 4:o + 24])
            if p_type == 1:
                self.segs.append((p_vaddr, p_filesz, p_memsz, p_off))
        self.end = end

    def read(self, addr, n):
        for vaddr, filesz, memsz, off in self.segs:
            if vaddr <= addr < vaddr + filesz:
                start = off + (addr - vaddr)
                return self.raw[start:start + min(n, vaddr + filesz - addr)]
        return b''

    def word(self, addr):
        b = self.read(addr, 4)
        return struct.unpack(self.end + 'I', b)[0] if len(b) == 4 else None

    def text_limit(self):
        return max(v + f for v, f, m, o in self.segs)


def decode(pc, w):
    op = w >> 26
    rs = (w >> 21) & 31
    rt = (w >> 16) & 31
    rd = (w >> 11) & 31
    sa = (w >> 6) & 31
    fn = w & 63
    imm = w & 0xFFFF
    simm = imm - 0x10000 if imm & 0x8000 else imm
    r = REG
    if w == 0:
        return 'nop'
    if op == 0:
        name = SPECIAL.get(fn)
        if not name:
            return '.word 0x%08X' % w
        if name in ('sll', 'srl', 'sra'):
            return '%s %s,%s,%d' % (name, r[rd], r[rt], sa)
        if name == 'jr':
            return 'jr %s' % r[rs]
        if name == 'jalr':
            return 'jalr %s,%s' % (r[rd], r[rs])
        if name in ('syscall', 'break', 'sync'):
            return name
        if name in ('mfhi', 'mflo'):
            return '%s %s' % (name, r[rd])
        if name in ('mthi', 'mtlo'):
            return '%s %s' % (name, r[rs])
        if fn in (0x0C,):
            return name
        return '%s %s,%s,%s' % (name, r[rd], r[rs], r[rt])
    if op == 0x0F:
        return 'lui %s,0x%04X' % (r[rt], imm)
    if op in (0x02, 0x03):
        target = ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
        return '%s 0x%08X' % (PRIMARY[op], target)
    name = PRIMARY.get(op)
    if not name:
        if op in (0x1F,):
            return 'sq %s,0x%X(%s)' % (r[rt], simm, r[rs])
        return '.word 0x%08X' % w
    if op in (0x04, 0x05, 0x06, 0x07):
        target = pc + 4 + (simm << 2)
        if op in (0x06,):
            return '%s %s,0x%08X' % (name, r[rs], target)
        if op in (0x07,):
            return '%s %s,0x%08X' % (name, r[rt], target)
        return '%s %s,%s,0x%08X' % (name, r[rs], r[rt], target)
    if name in LOADS_STORES or name == 'cache':
        return '%s %s,0x%X(%s)' % (name, r[rt], simm, r[rs])
    if op in (0x0C, 0x0D, 0x0E):
        return '%s %s,%s,0x%04X' % (name, r[rt], r[rs], imm)
    return '%s %s,%s,%d' % (name, r[rt], r[rs], simm)


def cmd_dis(elf, a, b):
    print('--- disasm 0x%08X .. 0x%08X ---' % (a, b))
    pc = a
    while pc < b:
        w = elf.word(pc)
        if w is None:
            print('%08X: <no file data>' % pc)
            break
        print('%08X: %08X  %s' % (pc, w, decode(pc, w)))
        pc += 4


def cmd_writes(elf, target):
    """Find lui+store pairs whose effective address equals target."""
    hi = (target >> 16) & 0xFFFF
    lo = target & 0xFFFF
    if lo & 0x8000:
        hi = (hi + 1) & 0xFFFF
        lo = lo - 0x10000
    print('--- candidate stores to 0x%08X (lui hi=0x%04X lo=%d) ---' % (target, hi, lo))
    hits = 0
    for vaddr, filesz, memsz, off in elf.segs:
        pc = vaddr
        while pc < vaddr + filesz:
            w = elf.word(pc)
            if w is not None and (w >> 26) == 0x0F and ((w >> 16) & 31) != 0:
                rt_lui = (w >> 16) & 31
                for k in range(1, 8):
                    w2 = elf.word(pc + 4 * k)
                    if w2 is None:
                        break
                    op = w2 >> 26
                    if op == 0x0F:
                        break
                    if op in (0x28, 0x29, 0x2B, 0x2A, 0x2E, 0x3F, 0x1F, 0x37, 0x2C, 0x2D, 0x3E):
                        rs = (w2 >> 21) & 31
                        imm = w2 & 0xFFFF
                        simm = imm - 0x10000 if imm & 0x8000 else imm
                        if rs == rt_lui and simm == lo:
                            print('  hit @0x%08X: %s' % (pc, decode(pc, w)))
                            for j in range(0, k + 1):
                                print('     %08X: %s' % (pc + 4 * j, decode(pc + 4 * j, elf.word(pc + 4 * j))))
                            hits += 1
                            break
            pc += 4
    print('total hits = %d' % hits)


def cmd_find(elf, addr):
    """Who references this address (lui/ori style) / who jumps here."""
    print('--- references to 0x%08X ---' % addr)
    hi = (addr >> 16) & 0xFFFF
    lo = addr & 0xFFFF
    if lo & 0x8000:
        hi = (hi + 1) & 0xFFFF
        lo = lo - 0x10000
    for vaddr, filesz, memsz, off in elf.segs:
        pc = vaddr
        while pc < vaddr + filesz:
            w = elf.word(pc)
            if w is not None:
                op = w >> 26
                if op in (0x02, 0x03):
                    t = ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
                    if t == addr:
                        print('  jump/call @0x%08X: %s' % (pc, decode(pc, w)))
                elif op == 0x0F and ((w >> 16) & 31) != 0:
                    rt_lui = (w >> 16) & 31
                    for k in range(1, 6):
                        w2 = elf.word(pc + 4 * k)
                        if w2 is None or (w2 >> 26) == 0x0F:
                            break
                        op2 = w2 >> 26
                        if op2 in (0x0D, 0x09, 0x0C, 0x0E):
                            if ((w2 >> 21) & 31) == rt_lui:
                                imm = w2 & 0xFFFF
                                simm = imm - 0x10000 if imm & 0x8000 else imm
                                if simm == lo:
                                    print('  addr-materialise @0x%08X: %s / %s' % (pc, decode(pc, w), decode(pc + 4 * k, w2)))
                                    break
            pc += 4


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return
    elf = Elf()
    print('entry=0x%08X  endian=%s  segs=%s' % (elf.entry, 'BE' if elf.end == '>' else 'LE',
          ', '.join('[0x%08X+0x%X file/0x%X mem]' % (v, f, m) for v, f, m, o in elf.segs)))
    cmd = sys.argv[1]
    if cmd == 'dis':
        cmd_dis(elf, int(sys.argv[2], 0), int(sys.argv[3], 0))
    elif cmd == 'writes':
        cmd_writes(elf, int(sys.argv[2], 0))
    elif cmd == 'find':
        cmd_find(elf, int(sys.argv[2], 0))


if __name__ == '__main__':
    main()
