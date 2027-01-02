# -*- coding: utf-8 -*-
"""Map the 16 IRX modules inside IOPRP300.IMG to their ELF layouts.

The image stores RESET / ROMDIR / EXTINFO as raw romdir payloads and the other
16 modules as ET_SCE_IRX ELF files (e_type 0xFF80) whose single PT_LOAD is
linked at vaddr 0, i.e. they must be relocated to whatever base the loader
picks. ph0 (type 0x70000080) is the SCE module-info block (name/exports/imports).

Usage:
  py tools\\vsr_irx_map.py [img] [json_out]
"""
import json
import struct
import sys

DEFAULT_IMG = r'D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera\build\tmp\IOPRP300.IMG'
DEFAULT_JSON = r'D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera\build\tmp\irx_modules.json'

ORDER = ['SYSMEM', 'LOADCORE', 'SIFCMD', 'SIFMAN', 'THREADMAN', 'IOMAN', 'MODLOAD',
         'FILEIO', 'CDVDMAN', 'CDVDFSV', 'LOADFILE', 'TIMEMANI', 'ROMDRV', 'EESYNC',
         'SYSCLIB', 'STDIO']


def elf_positions(buf):
    out = []
    i = 0
    while True:
        j = buf.find(b'\x7fELF', i)
        if j < 0:
            return out
        out.append(j)
        i = j + 1


def parse(buf, q):
    etype, mach, ever, entry, phoff, shoff, flags, ehsize, phent, phnum, shent, shnum, shstr = \
        struct.unpack_from('<HHIIIIIHHHHHH', buf, q + 16)
    segs = []
    info = None
    for k in range(phnum):
        o = q + phoff + k * phent
        pt, poff, pva, ppa, pfs, pms, pfl, pal = struct.unpack_from('<8I', buf, o)
        if pt == 1:
            segs.append({'off': poff, 'vaddr': pva, 'filesz': pfs, 'memsz': pms, 'flags': pfl})
        elif pt == 0x70000080:
            info = {'off': poff, 'filesz': pfs}
    end = max([phoff + phnum * phent, shoff + shnum * shent] +
              [s['off'] + s['filesz'] for s in segs])
    return {
        'elf_ofs': q,
        'etype': etype,
        'entry': entry,
        'phnum': phnum,
        'shnum': shnum,
        'shoff': shoff,
        'shentsize': shent,
        'info_block': info,
        'segments': segs,
        'file_len': end,
    }


def main():
    img = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_IMG
    out_json = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_JSON
    buf = open(img, 'rb').read()
    pos = elf_positions(buf)
    if len(pos) != len(ORDER):
        print('WARN: %d ELF headers, expected %d' % (len(pos), len(ORDER)))
    rows = []
    for name, q in zip(ORDER, pos):
        r = parse(buf, q)
        r['name'] = name
        # sanity: the module usually embeds its own name string
        body = buf[q:q + r['file_len']]
        r['name_string_found'] = name.encode() in body
        rows.append(r)

    print('%-10s %-8s %-8s %-9s %-8s %-8s %-6s %s' % (
        'module', 'elf_ofs', 'file_len', 'entry', 'body_off', 'filesz', 'memsz', 'name_str'))
    for r in rows:
        s = r['segments'][0] if r['segments'] else {'off': 0, 'filesz': 0, 'memsz': 0}
        print('%-10s 0x%-6X 0x%-6X 0x%-7X 0x%-6X 0x%-6X 0x%-6X %s' % (
            r['name'], r['elf_ofs'], r['file_len'], r['entry'], s['off'], s['filesz'],
            s['memsz'], 'yes' if r['name_string_found'] else 'no'))

    total = sum(r['segments'][0]['memsz'] for r in rows if r['segments'])
    print('\nsum of PT_LOAD memsz = 0x%X (%d bytes) of 2 MB IOP RAM' % (total, total))
    json.dump(rows, open(out_json, 'w', encoding='utf-8'), indent=2, ensure_ascii=False)
    print('json -> %s' % out_json)


if __name__ == '__main__':
    main()
