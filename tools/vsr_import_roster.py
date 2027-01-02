# -*- coding: utf-8 -*-
"""Independent cross-check of the IRX export/import graph (both IOP bundles).

Reads IOPRP300.IMG's 16 modules and IRXS.BIN's 17 modules straight out of the
ELF headers, re-parses every `.iopmod` export/import record with the documented
ps2sdk magic words, then answers the question the loader actually needs:

    for each module, which imported libs can be satisfied by another module in
    the same bundle, and which ones nobody exports (i.e. must come from the IOP
    ROM kernel or from a host-side stub)?

Record layout (see include/vsr/iop_mod.h and src/iop_mod.cpp):
    +0x00 u32 magic        0x41C00000 export / 0x41E00000 import
    +0x04 u32 must be 0
    +0x08 u32 (unused here)
    +0x0C char name[8]     lib name, NUL/space padded
    +0x14 u32 fptrs[]      export: offsets, 0-terminated
                           import: pairs {jump, ordinal}, {0,0}-terminated,
                                   jump == 0x03E00008 (`jr $ra` stub)

Usage:
  py tools\\vsr_import_roster.py [json_out]
"""
import json
import struct
import sys

ROOT = r'D:\C-User-Folders\Documents\deepseek-harness\default-workspace\vespera'
BUNDLES = [
    (ROOT + r'\build\tmp\IOPRP300.IMG', ROOT + r'\build\tmp\irx_modules.json', 'IOPRP300'),
    (ROOT + r'\build\tmp\IRXS.BIN', ROOT + r'\build\tmp\irxs_modules.json', 'IRXS'),
]
DEFAULT_JSON = ROOT + r'\build\tmp\import_roster.json'

EXPORT_MAGIC = 0x41C00000
IMPORT_MAGIC = 0x41E00000
STUB_JUMP = 0x03E00008


def rd32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def decode_name(b, p):
    raw = bytes(b[p:p + 8]).split(b'\x00')[0].rstrip(b' ')
    return raw.decode('latin-1')


def name_ok(b, p):
    got = False
    for i in range(8):
        c = b[p + i]
        if c in (0, 0x20):
            continue
        if c < 0x21 or c > 0x7E:
            return False
        got = True
    return got


def module_body(blob, elf_ofs):
    """Return (body_bytes, filesz) for the single PT_LOAD of an IRX module."""
    phoff = rd32(blob, elf_ofs + 28)
    phentsize = struct.unpack_from('<H', blob, elf_ofs + 42)[0]
    phnum = struct.unpack_from('<H', blob, elf_ofs + 44)[0]
    for k in range(phnum):
        o = elf_ofs + phoff + k * phentsize
        ptype, poff, pva, ppa, pfs, pms, pfl, pal = struct.unpack_from('<8I', blob, o)
        if ptype == 1:
            return blob[elf_ofs + poff:elf_ofs + poff + pfs], pfs
    return b'', 0


def scan_module(body, size, module, bundle):
    exports, imports = [], []
    off = 0
    while off + 20 <= size:
        magic = rd32(body, off)
        if magic not in (EXPORT_MAGIC, IMPORT_MAGIC) or rd32(body, off + 4) != 0 \
                or not name_ok(body, off + 12):
            off += 4
            continue
        name = decode_name(body, off + 12)
        p = off + 20
        if magic == EXPORT_MAGIC:
            fptrs = []
            ok = True
            while p + 4 <= size:
                v = rd32(body, p)
                if v == 0:
                    break
                if v >= size:
                    ok = False
                    break
                fptrs.append(v)
                p += 4
            if not ok:
                off += 4
                continue
            exports.append({'lib': name, 'module': module, 'bundle': bundle,
                            'symbols': len(fptrs)})
            off = p + 4
        else:
            stubs = []
            ok = True
            while p + 8 <= size:
                jump, second = rd32(body, p), rd32(body, p + 4)
                if jump == 0 and second == 0:
                    break
                if jump != STUB_JUMP:
                    ok = False
                    break
                stubs.append(second & 0xFFFF)
                p += 8
            if not ok:
                off += 4
                continue
            imports.append({'lib': name, 'module': module, 'bundle': bundle,
                            'stubs': len(stubs)})
            off = p + 8
    return exports, imports


def main():
    out_json = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_JSON
    all_exports, all_imports = [], []
    per_bundle = []
    for blob_path, json_path, tag in BUNDLES:
        blob = open(blob_path, 'rb').read()
        mods = json.load(open(json_path, encoding='utf-8'))
        ex, im = [], []
        for m in mods:
            body, size = module_body(blob, m['elf_ofs'])
            e, i = scan_module(body, size, m['name'], tag)
            ex += e
            im += i
        per_bundle.append((tag, len(mods), ex, im))
        all_exports += ex
        all_imports += im

    # lib -> providing module (first wins, mirrors boot order)
    provider = {}
    for e in all_exports:
        provider.setdefault(e['lib'], e)

    print('%-9s %-6s %-8s %-8s' % ('bundle', 'mods', 'exports', 'imports'))
    for tag, n, ex, im in per_bundle:
        print('%-9s %-6d %-8d %-8d' % (tag, n, sum(e['symbols'] for e in ex),
                                       sum(i['stubs'] for i in im)))
    ne = sum(e['symbols'] for e in all_exports)
    ni = sum(i['stubs'] for i in all_imports)
    print('\nTOTAL export tables=%d symbols=%d | import tables=%d stubs=%d'
          % (len(all_exports), ne, len(all_imports), ni))

    need = {}
    unmet = {}
    for i in all_imports:
        if i['lib'] in provider:
            need[i['lib']] = need.get(i['lib'], 0) + i['stubs']
        else:
            unmet[i['lib']] = unmet.get(i['lib'], 0) + i['stubs']
    print('\ncovered by bundle: %d tables, %d stubs' % (len(need), sum(need.values())))
    print('NOT covered      : %d tables, %d stubs  <-- IOP ROM kernel or host stubs'
          % (len(unmet), sum(unmet.values())))
    print('\n-- unmet libs (stub count | importers) --')
    who = {}
    for i in all_imports:
        if i['lib'] not in provider:
            who.setdefault(i['lib'], set()).add(i['module'])
    for lib, n in sorted(unmet.items(), key=lambda kv: -kv[1]):
        print('  %-14s %4d   %s' % (lib, n, ','.join(sorted(who[lib]))))

    json.dump({'exports': all_exports, 'imports': all_imports,
               'provider': {k: v['module'] for k, v in provider.items()},
               'unmet': {k: {'stubs': v, 'modules': sorted(who[k])} for k, v in unmet.items()}},
              open(out_json, 'w', encoding='utf-8'), indent=1, ensure_ascii=False)
    print('\njson -> %s' % out_json)


if __name__ == '__main__':
    main()
