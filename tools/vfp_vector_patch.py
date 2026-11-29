#!/usr/bin/env python3
"""Finds the VFP short-vector blocks of an iOS armv7 Mach-O and writes a C table that rewrites them as scalar code.

iPhone math libraries (vfpmathlibrary and friends) set FPSCR.LEN = 4 ("vmrs r0,fpscr; bic r0,#0x370000;
orr r0,#0x30000; vmsr fpscr,r0"), run VFP data-processing instructions on 4-register vectors, and restore FPSCR.
The PS Vita's Cortex-A9 has no short-vector mode: any VFP data-processing instruction with LEN != 0 is UNDEFINED
(crash on the console); Vita3K silently runs them as scalars (wrong matrices). Each block, from the vmsr that sets
LEN to the vmsr that clears it, is unrolled into scalar instructions following the ARM ARM rules:
  - registers are grouped in banks of 8 singles (s0-s7, s8-s15, ...) or 4 doubles (d0-d3, ...);
  - destination in bank 0 -> scalar operation;
  - otherwise element i uses Sd+i, Sn+i (wrapping inside their bank) and Sm+i, or Sm itself if Sm is in bank 0.
vfp_vector_apply() (source/vfp_vector.c, called from patch.c) copies each unrolled block to the thunk arena and replaces the original with a jump.

Usage: python3 -I vfp_vector_patch.py <executable> <out.h>
"""
import struct
import subprocess
import sys
import tempfile
import os


def load_armv7(path):
    raw = open(path, 'rb').read()
    if raw[:4] == b'\xca\xfe\xba\xbe':
        n = struct.unpack_from('>I', raw, 4)[0]
        for i in range(n):
            cpu, sub, off, size, _ = struct.unpack_from('>iiIII', raw, 8 + i * 20)
            if cpu == 12 and sub == 9:
                return raw[off:off + size]
    return raw


def text_range(m):
    ncmds = struct.unpack_from('<I', m, 16)[0]
    off = 28
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', m, off)
        if cmd == 1:
            ns = struct.unpack_from('<I', m, off + 48)[0]
            so = off + 56
            for _ in range(ns):
                name = m[so:so + 16].rstrip(b'\0').decode()
                addr, size, foff = struct.unpack_from('<III', m, so + 32)
                if name == '__text':
                    return addr, size, foff
                so += 68
        off += sz
    raise SystemExit('no __text')


def is32(h):
    return (h >> 11) >= 0x1D


LEN, STRIDE = 4, 1


def vfp_dp(w):
    """Decodes a VFP data-processing instruction (32-bit word, Thumb order hw1<<16|hw2). Returns dict or None."""
    if (w >> 24) & 0xFF != 0xEE or (w >> 9) & 7 != 5 or (w >> 4) & 1:
        return None
    opc1 = ((w >> 20) & 0xF) & 0b1011
    op = (w >> 6) & 1
    sz = (w >> 8) & 1
    vd, vn, vm = (w >> 12) & 0xF, (w >> 16) & 0xF, w & 0xF
    D, N, M = (w >> 22) & 1, (w >> 7) & 1, (w >> 5) & 1
    kind = None  # 'bin' (d,n,m), 'un' (d,m), 'imm' (d)
    if opc1 in (0b0000, 0b0001, 0b0010, 0b0011, 0b1000):
        kind = 'bin'
    elif opc1 == 0b1011:
        if not op:  # bit6 = 0: VMOV immediate
            kind = 'imm'
        else:
            opc2, opc3 = vn, (w >> 6) & 3
            if opc2 == 0 and opc3 in (1, 3):  # VMOV reg, VABS
                kind = 'un'
            elif opc2 == 1 and opc3 in (1, 3):  # VNEG, VSQRT
                kind = 'un'
            else:
                return {'scalar': True}  # VCMP / VCVT: never vector
    else:
        return None
    if sz:
        d, n, m = (D << 4) | vd, (N << 4) | vn, (M << 4) | vm
    else:
        d, n, m = (vd << 1) | D, (vn << 1) | N, (vm << 1) | M
    return {'kind': kind, 'sz': sz, 'd': d, 'n': n, 'm': m, 'w': w}


def encode(w, sz, d, n, m):
    w &= ~((1 << 22) | (0xF << 12) | (0xF << 16) | (1 << 7) | (1 << 5) | 0xF)
    if sz:
        w |= ((d >> 4) & 1) << 22 | (d & 0xF) << 12 | ((n >> 4) & 1) << 7 | (n & 0xF) << 16 | ((m >> 4) & 1) << 5 | (m & 0xF)
    else:
        w |= (d & 1) << 22 | (d >> 1) << 12 | (n & 1) << 7 | (n >> 1) << 16 | (m & 1) << 5 | (m >> 1)
    return w


def unroll(i):
    bank = 4 if i['sz'] else 8
    d, n, m = i['d'], i['n'], i['m']
    if d < bank or (i['sz'] and d >= 16):  # bank 0 (or D16-D31): scalar
        return [i['w']]
    out = []
    m_scalar = m < bank
    for e in range(LEN):
        de = (d // bank) * bank + (d + e * STRIDE) % bank
        ne = (n // bank) * bank + (n + e * STRIDE) % bank
        me = m if m_scalar else (m // bank) * bank + (m + e * STRIDE) % bank
        out.append(encode(i['w'], i['sz'], de, ne if i['kind'] == 'bin' else n, me if i['kind'] != 'imm' else m))
    return out


def thumb_pc_relative(h, h2):
    if is32(h):
        if (h & 0xF800) == 0xF000 and (h2 & 0x8000):
            return True
        if (h & 0xF) == 0xF and ((h & 0xFE00) in (0xF800, 0xE800) or (h & 0xFB00) == 0xF200):
            return True
        return False
    if (h & 0xF800) in (0x4800, 0xA000) or (h & 0xFF78) == 0x4478 or (h & 0xFF00) == 0x4700:
        return True
    if (h & 0xF000) == 0xD000 or (h & 0xF800) == 0xE000 or (h & 0xF500) == 0xB100 or (h & 0xFF00) == 0xBF00 and (h & 0xF):
        return True  # branches, cbz, IT
    return False


def main():
    exe, out = sys.argv[1], sys.argv[2]
    m = load_armv7(exe)
    taddr, tsize, toff = text_range(m)
    text = m[toff:toff + tsize]
    hw = lambda a: struct.unpack_from('<H', text, a - taddr)[0]
    # instruction boundaries from objdump (Thumb)
    with tempfile.NamedTemporaryFile(suffix='.bin', delete=False) as f:
        f.write(text)
        tmp = f.name
    dis = subprocess.run(['arm-vita-eabi-objdump', '-D', '-b', 'binary', '-m', 'arm', '-M', 'force-thumb',
                          '--adjust-vma=0x%x' % taddr, tmp], capture_output=True, text=True).stdout
    os.unlink(tmp)
    insns = []  # (addr, text)
    for line in dis.splitlines():
        p = line.split(':', 1)
        if len(p) == 2 and p[0].strip() and all(c in '0123456789abcdef' for c in p[0].strip()):
            insns.append((int(p[0], 16), p[1].strip()))
    VMSR = 0xEEE10A10  # vmsr fpscr, r0
    blocks, skipped = [], 0
    idx = {a: k for k, (a, _) in enumerate(insns)}
    for k, (a, t) in enumerate(insns):
        if '#196608' not in t or 'orr' not in t:
            continue
        if k + 1 >= len(insns):
            continue
        sa = insns[k + 1][0]
        if (hw(sa) << 16 | hw(sa + 2)) != VMSR:
            continue
        # walk to the vmsr that clears LEN
        code, ok, j = [], True, k + 2
        while j < len(insns):
            ia = insns[j][0]
            h = hw(ia)
            if is32(h):
                h2 = hw(ia + 2)
                w = h << 16 | h2
                if w == VMSR:
                    break
                if thumb_pc_relative(h, h2):
                    ok = False
                    break
                dp = vfp_dp(w)
                words = unroll(dp) if dp and 'kind' in dp else [w]
                for x in words:
                    code += [x >> 16, x & 0xFFFF]
            else:
                if thumb_pc_relative(h, 0):
                    ok = False
                    break
                code.append(h)
            j += 1
            if j - k > 400:
                ok = False
                break
        if not ok or j >= len(insns):
            skipped += 1
            continue
        end = insns[j][0] + 4  # after the vmsr that clears LEN
        code += [VMSR >> 16, VMSR & 0xFFFF]  # executed as is (r0 has LEN cleared)
        if end - sa < 10:
            skipped += 1
            continue
        blocks.append((sa, end, code))
    with open(out, 'w') as f:
        f.write('// Generated by tools/vfp_vector_patch.py from %s: %d VFP short-vector blocks unrolled to scalar code\n'
                % (os.path.basename(exe), len(blocks)))
        f.write('// (%d skipped). Each entry: start (the vmsr setting LEN=4), end (after the vmsr clearing it), code.\n'
                % skipped)
        f.write('#pragma once\n#include "vfp_vector.h"\n')
        for b, (sa, end, code) in enumerate(blocks):
            f.write('static const uint16_t vfp_vec_code_%d[] = {%s};\n' % (b, ', '.join('0x%04X' % h for h in code)))
        f.write('static const vfp_vec_block vfp_vec_blocks[] = {\n')
        for b, (sa, end, code) in enumerate(blocks):
            f.write('    {0x%X, 0x%X, %d, vfp_vec_code_%d},\n' % (sa, end, len(code), b))
        f.write('};\n#define VFP_VEC_BLOCKS %d\n' % len(blocks))
    print('%d blocks, %d skipped -> %s' % (len(blocks), skipped, out))


if __name__ == '__main__':
    main()
