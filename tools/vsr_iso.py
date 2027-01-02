# -*- coding: utf-8 -*-
"""Extract files from a Mode2/2352 PS2 ISO and dump IOPRP romdir contents.

Usage:
  py tools\\vsr_iso.py list
  py tools\\vsr_iso.py get IOPRP300.IMG <out_path>
"""
import os
import struct
import sys

ISO_PATH = r'C:\iso\Nexus.iso'
SECTOR = 2352


def sector(n):
    with open(ISO_PATH, 'rb') as f:
        f.seek(n * SECTOR)
        raw = f.read(SECTOR)
    if len(raw) < 2048:
        return b''
    return raw[24:24 + 2048] if raw[15] == 2 else raw[16:16 + 2048]


def walk():
    out = []
    pvd = sector(16)
    root_lba = struct.unpack('<I', pvd[156 + 2:156 + 6])[0]
    root_size = struct.unpack('<I', pvd[156 + 10:156 + 14])[0]
    stack = [(root_lba, root_size, '')]
    while stack:
        lba, size, prefix = stack.pop()
        data = b''.join(sector(lba + i) for i in range((size + 2047) // 2048))
        off = 0
        while off < len(data):
            n = data[off]
            if n == 0:
                off = (off // 2048 + 1) * 2048
                continue
            rec = data[off:off + n]
            ext_lba = struct.unpack('<I', rec[2:6])[0]
            ext_size = struct.unpack('<I', rec[10:14])[0]
            flags = rec[25]
            namelen = rec[32]
            name = rec[33:33 + namelen].decode('latin-1').split(';')[0]
            if name not in ('\x00', '\x01'):
                full = prefix + name
                if flags & 0x02:
                    stack.append((ext_lba, ext_size, full + '/'))
                else:
                    out.append((full, ext_lba, ext_size))
            off += n
    return out


def read_file(lba, size):
    return b''.join(sector(lba + i) for i in range((size + 2047) // 2048))[:size]


def romdir_dump(blob):
    """IOPRP images use the BIOS romdir layout: 16-byte entries then 16-aligned data."""
    off = 0
    entries = []
    while True:
        raw = blob[off:off + 16]
        if len(raw) < 16:
            break
        name = raw[:10].split(b'\x00')[0].decode('latin-1')
        ext = struct.unpack('<H', raw[10:12])[0]
        size = struct.unpack('<I', raw[12:16])[0]
        if not name and size == 0:
            off += 16
            break
        entries.append((name, ext, size))
        off += 16
    data_start = (off + 15) & ~15
    print('  romdir entries: %d, data starts at +0x%X' % (len(entries), data_start))
    cur = data_start
    for name, ext, size in entries:
        print('    %-14s extinfo=%-6d size=%-8d ofs=+0x%X' % (name, ext, size, cur))
        cur = (cur + size + 15) & ~15


def main():
    files = walk()
    if len(sys.argv) < 2 or sys.argv[1] == 'list':
        print('ISO %s: %d files' % (ISO_PATH, len(files)))
        for name, lba, size in sorted(files):
            print('  %-40s lba=%-7d size=%d' % (name, lba, size))
        return
    args = sys.argv[1:]
    if args and args[0].lower() == 'get':
        args = args[1:]
    want = args[0].upper()
    out = args[1] if len(args) > 1 else None
    for name, lba, size in files:
        if name.upper() == want or name.upper().endswith('/' + want):
            blob = read_file(lba, size)
            print('%s: %d bytes' % (name, len(blob)))
            print('  first bytes: %s' % ' '.join('%02X' % b for b in blob[:16]))
            if out:
                with open(out, 'wb') as f:
                    f.write(blob)
                print('  written -> %s' % out)
            romdir_dump(blob)
            return
    print('not found: %s' % want)


if __name__ == '__main__':
    main()
