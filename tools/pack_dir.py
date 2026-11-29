#!/usr/bin/env python3
"""Packs a directory with many files into <dir>.pak for the loader (darwin.c memfile_get).

The Vita's file system scans a directory linearly on every open / stat: with thousands of files (NBA JAM's
res/audio: 4404 sounds) each fopen costs 100-400 ms on the console. The loader serves files of <dir>/ from
<dir>.pak when it exists (index in RAM, one descriptor), so the loose files are never opened.

Format: b"NJPK", u32 count, count x {u32 FNV-1a hash of the file name, u32 offset, u32 size}, file data.
Usage: python3 -I tools/pack_dir.py <directory> [--min-files N]   (skips directories with fewer than N files)
"""
import os
import struct
import sys


def fnv1a(name):
    h = 2166136261
    for b in name.encode():
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def pack(d):
    d = d.rstrip('/')
    names = sorted(n for n in os.listdir(d) if os.path.isfile(os.path.join(d, n)))
    hashes = {}
    for n in names:
        h = fnv1a(n)
        if h in hashes:
            sys.exit(f'hash collision: {n} / {hashes[h]}')
        hashes[h] = n
    out = d + '.pak'
    off = 8 + 12 * len(names)
    index, sizes = [], []
    for n in names:
        sz = os.path.getsize(os.path.join(d, n))
        index.append(struct.pack('<III', fnv1a(n), off, sz))
        off += sz
    with open(out, 'wb') as f:
        f.write(b'NJPK' + struct.pack('<I', len(names)))
        f.write(b''.join(index))
        for n in names:
            with open(os.path.join(d, n), 'rb') as g:
                f.write(g.read())
    print(f'{out}: {len(names)} files, {off / 1e6:.1f} MB')
    return out


if __name__ == '__main__':
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    min_files = int(sys.argv[sys.argv.index('--min-files') + 1]) if '--min-files' in sys.argv else 0
    d = sys.argv[1]
    n = sum(1 for x in os.listdir(d) if os.path.isfile(os.path.join(d, x)))
    if n < min_files:
        print(f'{d}: {n} files, not packed')
    else:
        pack(d)
