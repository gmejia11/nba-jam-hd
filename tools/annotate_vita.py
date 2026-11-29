#!/usr/bin/env python3
"""Disassembles Thumb functions of the Mach-O (armv7 slice) with VitaSDK's objdump and annotates:
  - PIC loads (ldr rX,[pc,#n] ; add rX,pc)  -> selector, class, CFString, C string or symbol
  - calls to __symbol_stub4                 -> import name
  - bl/blx to local functions               -> symbol name

Usage: python3 -I annotate_vita.py <executable> [--arm] <symbol|0xaddr> [...]
       python3 -I annotate_vita.py <executable> --find <text>     (lists symbols containing <text>)
  --arm: the functions are ARM code (some games are built in ARM mode); resolves movw/movt + add/ldr pc PIC.
"""
import bisect
import os
import re
import struct
import subprocess
import sys


def load(path):
    raw = open(path, 'rb').read()
    if raw[:4] == b'\xca\xfe\xba\xbe':
        n = struct.unpack_from('>I', raw, 4)[0]
        for i in range(n):
            cpu, sub, off, size, _ = struct.unpack_from('>iiIII', raw, 8 + i * 20)
            if cpu == 12 and sub == 9:
                raw = raw[off:off + size]
                break
    return raw


def main():
    arm = '--arm' in sys.argv
    if arm:
        sys.argv.remove('--arm')
    path = sys.argv[1]
    m = load(path)
    ncmds = struct.unpack_from('<I', m, 16)[0]
    off, segs, sects = 28, [], []
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', m, off)
        if cmd == 1:
            vm, vs, fo, fs = struct.unpack_from('<4I', m, off + 24)
            segs.append((vm, vs, fo, fs))
            ns = struct.unpack_from('<I', m, off + 48)[0]
            so = off + 56
            for _ in range(ns):
                sn = m[so:so + 16].rstrip(b'\0').decode()
                a, s = struct.unpack_from('<II', m, so + 32)
                fl, r1 = struct.unpack_from('<II', m, so + 56)
                sects.append(dict(name=sn, addr=a, size=s, type=fl & 0xFF, r1=r1))
                so += 68
        elif cmd == 2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', m, off + 8)
        elif cmd == 0xB:
            dy = struct.unpack_from('<18I', m, off + 8)
        off += sz

    def r32(va):
        for vm, vs, fo, fs in segs:
            if vm <= va < vm + fs:
                return struct.unpack_from('<I', m, fo + va - vm)[0]
        return None

    def cstr(va):
        for vm, vs, fo, fs in segs:
            if vm <= va < vm + fs:
                o = fo + va - vm
                return m[o:m.index(b'\0', o)].decode('latin1')
        return None

    names, syms = [], []
    for i in range(nsyms):
        strx, t, sec, desc, v = struct.unpack_from('<IBBhI', m, symoff + i * 12)
        n = m[stroff + strx:m.index(b'\0', stroff + strx)].decode('latin1')
        names.append(n)
        if not t & 0xE0 and (t & 0x0E) == 0x0E and n:
            syms.append((v, n))
    syms.sort()
    addrs = [a for a, _ in syms]
    by_name = {n: a for a, n in syms}

    slot_import = {}
    for s in sects:
        if s['type'] in (6, 7):
            for i in range(s['size'] // 4):
                idx = struct.unpack_from('<I', m, dy[12] + (s['r1'] + i) * 4)[0]
                if not idx & 0xC0000000:
                    slot_import[s['addr'] + i * 4] = names[idx]
    for i in range(dy[15]):
        a, info = struct.unpack_from('<iI', m, dy[14] + i * 8)
        slot_import[a] = names[info & 0xFFFFFF]
    stub_name = {}
    for s in sects:
        if s['name'] == '__symbol_stub4':
            for a in range(s['addr'], s['addr'] + s['size'], 12):
                stub_name[a] = slot_import.get(r32(a + 8), '?')

    def sect_of(va):
        for s in sects:
            if s['addr'] <= va < s['addr'] + s['size']:
                return s['name']
        return None

    def describe(va):
        sn = sect_of(va)
        if va in slot_import:
            return f'&{slot_import[va]}'
        if sn == '__objc_selrefs':
            return f'@selector({cstr(r32(va))})'
        if sn == '__objc_classrefs' or sn == '__objc_superrefs':
            tgt = r32(va)
            i = bisect.bisect_right(addrs, tgt) - 1
            return f'classref {syms[i][1] if tgt and i >= 0 and addrs[i] == tgt else "?"}'
        if sn == '__cfstring':
            return f'@"{cstr(r32(va + 8))}"'
        if sn in ('__cstring', '__objc_methname'):
            return f'"{cstr(va)}"'
        i = bisect.bisect_right(addrs, va) - 1
        if i >= 0:
            return f'{syms[i][1]}+{va - addrs[i]:#x}' if va != addrs[i] else syms[i][1]
        return hex(va)

    if sys.argv[2] == '--find':
        for a, n in syms:
            if sys.argv[3] in n:
                print(f'{a:#08x} {n}')
        return

    objdump = os.path.join(os.environ.get('VITASDK', '/usr/local/vitasdk'), 'bin', 'arm-vita-eabi-objdump')
    tmp = path + '.armv7.tmp'
    open(tmp, 'wb').write(m)
    text = next(s for s in sects if s['name'] == '__text')
    for target in sys.argv[2:]:
        start = int(target, 16) if target.startswith('0x') else by_name.get(target)
        if start is None:
            print(f'symbol not found: {target}')
            continue
        start &= ~1 if not arm else ~3
        i = bisect.bisect_right(addrs, start)
        end = addrs[i] if i < len(addrs) else text['addr'] + text['size']
        end = min(end, start + 0x2000)
        mode = [] if arm else ['-Mforce-thumb']
        out = subprocess.run([objdump, '-D', '-b', 'binary', '-marm', *mode, '--adjust-vma=0x1000',
                              f'--start-address={start:#x}', f'--stop-address={end:#x}', tmp],
                             capture_output=True, text=True).stdout
        print(f'==== {describe(start)} @ {start:#x}')
        pending = {}  # reg -> literal value awaiting "add reg, pc"
        movw = {}  # ARM: reg -> value built by movw/movt
        for line in out.splitlines():
            mm = re.match(r'\s*([0-9a-f]+):\t[0-9a-f ]+\t(.*)', line)
            if not mm:
                continue
            pc, ins = int(mm.group(1), 16), mm.group(2)
            note = ''
            lm = re.match(r'ldr(?:\.w)?\s+(r\d+|ip|lr|sl|fp), \[pc, #\d+\]\s+; \(0x([0-9a-f]+)\)', ins)
            if lm:
                pending[lm.group(1)] = r32(int(lm.group(2), 16))
            am = re.match(r'add\s+(r\d+|ip|lr|sl|fp), pc', ins)
            if am and am.group(1) in pending and pending[am.group(1)] is not None:
                tgt = (pending.pop(am.group(1)) + pc + 4) & 0xFFFFFFFF
                note = describe(tgt)
            if arm:
                mw = re.match(r'movw\s+(\w+), #(\d+)', ins)
                if mw:
                    movw[mw.group(1)] = int(mw.group(2))
                mt = re.match(r'movt\s+(\w+), #(\d+)', ins)
                if mt and mt.group(1) in movw:
                    movw[mt.group(1)] = (movw[mt.group(1)] & 0xFFFF) | int(mt.group(2)) << 16
                ap = re.match(r'add\s+(\w+), pc, (\w+)', ins)
                if ap and ap.group(2) in movw:
                    note = describe((movw[ap.group(2)] + pc + 8) & 0xFFFFFFFF)
                lp = re.match(r'ldr\s+(\w+), \[pc, (\w+)\]', ins)
                if lp and lp.group(2) in movw:
                    slot = (movw[lp.group(2)] + pc + 8) & 0xFFFFFFFF
                    note = 'load ' + describe(slot)
            bm = re.match(r'blx?\s+0x([0-9a-f]+)', ins)
            if bm:
                t = int(bm.group(1), 16)
                note = stub_name.get(t) or describe(t)
            print(f'  {pc:6x}: {ins:44} {"; " + note if note else ""}')
    os.remove(tmp)


if __name__ == '__main__':
    main()
