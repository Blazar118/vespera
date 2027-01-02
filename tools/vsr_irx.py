# -*- coding: utf-8 -*-
"""Parse the IOPRP300.IMG romdir and dump each embedded module's ELF layout.

Produces a table (and optional JSON) that the IOP loader can be written against:
module name, file offset, size, entry, load segments (vaddr/file/mem), extinfo.

Usage:
  py tools\\vsr_irx.py [img_path] [json_out]
"""
import json
import struct
import sys

DEFAULT_IMG = r'D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera\build\tmp\IOPRP300.IMG'
DEFAULT_JSON = r'D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera\build\tmp\irx_table.json'


def parse_romdir(blob):
    off = 0
    entries = []
    while off + 16 <= len(blob):
        raw = blob[off:off + 16]
        name = raw[:10].split(b'\x00')[0].decode('latin-1')
        ext = struct.unpack('<H', raw[10:12])[0]
        size = struct.unpack('<I', raw[12:16])[0]
        if not name and size == 0:
            off += 16
            break
        entries.append({'name': name, 'extinfo': ext, 'size': size})
        off += 16
    data = (off + 15) & ~15
    for e in entries:
        e['offset'] = data
        data = (data + e['size'] + 15) & ~15
    return entries


def parse_elf(blob, base, size):
    out = {}
    if size < 52 or blob[base:base + 4] != b'\x7fELF':
        out['type'] = 'raw'
        return out
    e = blob[base:base + size]
    out['type'] = 'elf'
    out['entry'] = struct.unpack('<I', e[24:28])[0]
    phoff = struct.unpack('<I', e[28:32])[0]
    phnum = struct.unpack('<H', e[44:46])[0]
    phentsize = struct.unpack('<H', e[42:44])[0]
    flags = struct.unpack('<I', e[36:40])[0]
    out['flags'] = '0x%08X' % flags
    segs = []
    for i in range(phnum):
        o = phoff + i * phentsize
        ptype = struct.unpack('<I', e[o:o + 4])[0]
        if ptype != 1:
            continue
        p_off, p_vaddr, p_paddr, p_filesz, p_memsz = struct.unpack('<5I', e[o + 4:o + 24])
        segs.append({'off': p_off, 'vaddr': p_vaddr, 'filesz': p_filesz, 'memsz': p_memsz})
    out['segments'] = segs
    return out


def main():
    img_path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_IMG
    json_out = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_JSON
    with open(img_path, 'rb') as f:
        blob = f.read()
    entries = parse_romdir(blob)
    print('IOPRP image: %s (%d bytes), %d modules' % (img_path, len(blob), len(entries)))
    table = []
    for e in entries:
        info = parse_elf(blob, e['offset'], e['size'])
        row = dict(e)
        row.update(info)
        table.append(row)
        segs = info.get('segments') or []
        seg_txt = ' | '.join('[0x%08X f=0x%-6X m=0x%-6X]' % (s['vaddr'], s['filesz'], s['memsz'])
                             for s in segs)
        print('  %-10s +0x%-6X size=%-6d ext=%-3d %s entry=%s' % (
            e['name'], e['offset'], e['size'], e['extinfo'], info.get('type'),
            ('0x%08X' % info['entry']) if 'entry' in info else '-'))
        if seg_txt:
            print('             %s' % seg_txt)
    with open(json_out, 'w', encoding='utf-8') as f:
        json.dump(table, f, indent=2, ensure_ascii=False)
    print('json -> %s' % json_out)


if __name__ == '__main__':
    main()
