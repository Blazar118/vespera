# -*- coding: utf-8 -*-
"""Decode IRXS.BIN (the game's own IOP module bundle).

Layout (verified on C:\\iso\\Nexus.iso, SLPS_204.20):

    u32         header_size        (0x34, ignored by the parser)
    u32[N]      module_size[N]     17 entries, N inferred from the first ELF magic
    ...         padding
    at 0x100    module[0] ELF, then each next module starts at the previous
                start + round_up(size, 0x10) (+0x10/0x20/0x30 slack observed)

Every module is an ET_SCE_IRX ELF (e_type 0xFF80) with a single PT_LOAD at
vaddr 0, i.e. exactly the same relocation rules as IOPRP300.IMG. The module
name lives in `.iopmod` at +0x18 (8 bytes), version at +0x16, entry at +0x04.

Usage:
  py tools\\vsr_irxs.py [bin] [json_out]
"""
import json
import re
import struct
import sys

DEFAULT_BIN = r'D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera\build\tmp\IRXS.BIN'
DEFAULT_JSON = r'D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera\build\tmp\irxs_modules.json'

# `.iopmod` field order is not stable between builds, so the name is taken from
# the module's own `PsII<name> <ver>` export signature first; these are the ones
# whose `.iopmod` still carries the name as plain text.
FALLBACK_NAMES = {
    12: 'multi_streamer',
    13: 'rtfsiop',
    15: 'SCE_USB_KEYBOARD_SAMPLE',
    16: 'SCE_USB_MOUSE_SAMPLE',
}


def elf_offsets(buf):
    out, i = [], 0
    while True:
        j = buf.find(b'\x7fELF', i)
        if j < 0:
            return out
        out.append(j)
        i = j + 1


def parse(buf, q, idx, end=None):
    if end is None:
        end = min(len(buf), q + 0x40000)
    etype, mach, ever, entry, phoff, shoff, flags, ehsize, phent, phnum, shent, shnum, shstr = \
        struct.unpack_from('<HHIIIIIHHHHHH', buf, q + 16)
    info = seg = None
    for k in range(phnum):
        pt, poff, pva, ppa, pfs, pms, pfl, pal = struct.unpack_from('<8I', buf, q + phoff + k * phent)
        if pt == 0x70000080:
            info = (poff, pfs)
        elif pt == 1:
            seg = {'off': poff, 'filesz': pfs, 'memsz': pms}
    name = ''
    ver = ''
    if info:
        raw = buf[q + info[0]:q + info[0] + info[1]]
        m = re.search(rb'PsII([A-Za-z0-9_]{2,16})\s+([0-9]{4})', buf[q:end])
        if not m:
            m = re.search(rb'PsII([A-Za-z0-9_]{2,16})\s+([0-9]{4})', raw)
        if m:
            name = m.group(1).decode('latin-1')
            ver = m.group(2).decode('latin-1')
        else:
            m2 = re.search(rb'([A-Za-z0-9_ ]{3,31})\x00', raw[0x18:])
            if m2:
                name = m2.group(1).decode('latin-1').strip()
    if not name:
        name = FALLBACK_NAMES.get(idx, '?')
    return {
        'index': idx,
        'name': name,
        'elf_ofs': q,
        'entry': entry,
        'version': ver,
        'segment': seg,
    }


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_BIN
    out_json = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_JSON
    buf = open(path, 'rb').read()
    pos = elf_offsets(buf)
    header_size, = struct.unpack_from('<I', buf, 0)
    sizes = [struct.unpack_from('<I', buf, 4 + 4 * k)[0] for k in range(len(pos))]

    rows = [parse(buf, q, i, pos[i + 1] if i + 1 < len(pos) else len(buf))
            for i, q in enumerate(pos)]
    print('IRXS.BIN %d bytes, header_size=0x%X, %d modules\n' % (len(buf), header_size, len(rows)))
    print('%-3s %-24s %-8s %-7s %-6s %-8s %-8s %s' % (
        '#', 'module', 'elf_ofs', 'entry', 'ver', 'filesz', 'memsz', 'size_field'))
    for r in rows:
        s = r['segment'] or {'filesz': 0, 'memsz': 0}
        print('%-3d %-24s 0x%-6X 0x%-5X %-6s 0x%-6X 0x%-6X 0x%X' % (
            r['index'], r['name'], r['elf_ofs'], r['entry'], r['version'],
            s['filesz'], s['memsz'], sizes[r['index']]))
    total = sum((r['segment'] or {}).get('memsz', 0) for r in rows)
    print('\nsum of PT_LOAD memsz = 0x%X (%d bytes)' % (total, total))
    json.dump(rows, open(out_json, 'w', encoding='utf-8'), indent=2, ensure_ascii=False)
    print('json -> %s' % out_json)


if __name__ == '__main__':
    main()

