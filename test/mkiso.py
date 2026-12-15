#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 Laine Jones
"""mkiso.py - a small plain ISO 9660 image for cdfstest.

  mkiso.py OUT.iso [--volume CDFSTEST]

  S/STARTUP-SEQUENCE      the image is marked bootable ("AMIGA BOOT")
  DATA.TXT                3000 bytes
  EMPTY1, EMPTY2          empty, with the same start sector as DATA.TXT, as
                          some mastering programs write them
  DIR1/DIR2/DEEP.TXT      for the parents
"""
import argparse, struct

SEC = 2048
ROOT, SDIR, DIR1, DIR2, STARTUP, DATA, DEEP, END = 20, 21, 22, 23, 24, 25, 27, 28


def both32(v): return struct.pack('<I', v) + struct.pack('>I', v)
def both16(v): return struct.pack('<H', v) + struct.pack('>H', v)


def record(name, extent, size, isdir=False):
    r = bytearray([0, 0]) + both32(extent) + both32(size) + bytes([126, 1, 1, 0, 0, 0, 0])
    r += bytes([2 if isdir else 0, 0, 0]) + both16(1) + bytes([len(name)]) + name
    if len(r) & 1:
        r.append(0)
    r[0] = len(r)
    return bytes(r)


def directory(me, parent, *entries):
    return (record(b'\0', me, SEC, True) + record(b'\1', parent, SEC, True) + b''.join(entries)).ljust(SEC, b'\0')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--volume', default='CDFSTEST')
    a = ap.parse_args()
    startup = b'Echo "booted from the CD"\n'
    data = (a.volume.encode() + b' 0123456789abcdef\n') * 200
    data = data[:3000]
    total = END + 150                                   # some drives want 300 KB at least
    dirs = [(b'\0', ROOT, 1), (b'DIR1', DIR1, 1), (b'S', SDIR, 1), (b'DIR2', DIR2, 2)]
    ptl = b''.join(struct.pack('<BBIH', len(n), 0, e, p) + n + b'\0' * (len(n) & 1) for n, e, p in dirs)
    ptm = b''.join(struct.pack('>BBIH', len(n), 0, e, p) + n + b'\0' * (len(n) & 1) for n, e, p in dirs)
    pvd = bytearray(SEC)
    pvd[0:7] = b'\1CD001\1'
    pvd[8:40] = b'AMIGA BOOT'.ljust(32)
    pvd[40:72] = a.volume.encode().ljust(32)
    pvd[80:88] = both32(total)
    pvd[120:132] = both16(1) + both16(1) + both16(SEC)
    pvd[132:140] = both32(len(ptl))
    pvd[140:144] = struct.pack('<I', 18)
    pvd[148:152] = struct.pack('>I', 19)
    pvd[156:190] = record(b'\0', ROOT, SEC, True)
    pvd[190:813] = b' ' * 623
    for o in (813, 830, 847, 864):
        pvd[o:o + 17] = b'0' * 16 + b'\0'
    pvd[881] = 1

    img = bytearray(total * SEC)

    def put(sec, b):
        img[sec * SEC:sec * SEC + len(b)] = b

    put(16, pvd)
    put(17, b'\xffCD001\1')
    put(18, ptl)
    put(19, ptm)
    put(ROOT, directory(ROOT, ROOT,
                        record(b'DATA.TXT;1', DATA, len(data)),
                        record(b'DIR1', DIR1, SEC, True),
                        record(b'EMPTY1.;1', DATA, 0),
                        record(b'EMPTY2.;1', DATA, 0),
                        record(b'S', SDIR, SEC, True)))
    put(SDIR, directory(SDIR, ROOT, record(b'STARTUP-SEQUENCE;1', STARTUP, len(startup))))
    put(DIR1, directory(DIR1, ROOT, record(b'DIR2', DIR2, SEC, True)))
    put(DIR2, directory(DIR2, DIR1, record(b'DEEP.TXT;1', DEEP, 5)))
    put(STARTUP, startup)
    put(DATA, data)
    put(DEEP, b'deep\n')
    with open(a.out, 'wb') as f:
        f.write(img)


if __name__ == '__main__':
    main()
