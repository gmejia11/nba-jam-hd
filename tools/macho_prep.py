#!/usr/bin/env python3
"""Prepares an iOS executable (32-bit Mach-O, non-PIE MH_EXECUTE, armv6/armv7) for the PS Vita loader.

Supports thin (0xFEEDFACE) and fat/universal (0xCAFEBABE) binaries, picking the best ARM slice.
Detects FairPlay encryption (LC_ENCRYPTION_INFO).
Computes the absolute pointers that must be relocated when the image is loaded (rebase.bin)
and lists every dynamic import.

Usage: python3 -I macho_prep.py <Executable> <rebase.bin> [--report report.txt] [--arch armv7|armv6]
"""
import bisect
import os
import struct
import sys
from collections import Counter

LC_SEGMENT = 0x1
LC_SYMTAB = 0x2
LC_DYSYMTAB = 0xB
LC_ENCRYPTION_INFO = 0x21
LC_DYLD_INFO = 0x22
LC_DYLD_INFO_ONLY = 0x80000022
S_ZEROFILL = 0x1
S_NON_LAZY = 0x6
S_LAZY = 0x7
INDIRECT_LOCAL = 0x80000000
INDIRECT_ABS = 0x40000000
N_STAB = 0xE0
N_TYPE = 0x0E
N_SECT = 0x0E
N_EXT = 0x01
N_ARM_THUMB_DEF = 0x0008

CPU_TYPE_ARM = 12
CPU_SUBTYPE_ARM_V6 = 6
CPU_SUBTYPE_ARM_V7 = 9
CPU_SUBTYPE_ARM_V7S = 11


def parse(path, preferred_arch=None):
    with open(path, 'rb') as f:
        raw_data = f.read()

    slice_offset = 0
    slice_size = len(raw_data)
    detected_arch = "unknown"

    # FAT Mach-O? (big-endian 0xCAFEBABE)
    if len(raw_data) >= 8 and raw_data[:4] in (b'\xca\xfe\xba\xbe', b'\xbe\xba\xfe\xca'):
        magic, nfat = struct.unpack_from('>2I', raw_data, 0)
        archs = []
        for i in range(nfat):
            cputype, cpusubtype, offset, size, align = struct.unpack_from('>5I', raw_data, 8 + i * 20)
            arch_name = "arm"
            if cputype == CPU_TYPE_ARM:
                if cpusubtype == CPU_SUBTYPE_ARM_V6:
                    arch_name = "armv6"
                elif cpusubtype == CPU_SUBTYPE_ARM_V7:
                    arch_name = "armv7"
                elif cpusubtype == CPU_SUBTYPE_ARM_V7S:
                    arch_name = "armv7s"
            archs.append((arch_name, cputype, cpusubtype, offset, size))

        # Pick a slice
        chosen = None
        if preferred_arch:
            for a in archs:
                if a[0] == preferred_arch.lower():
                    chosen = a
                    break
        if not chosen:
            # Prefer armv7 over armv6
            for a in archs:
                if a[0] in ("armv7", "armv7s"):
                    chosen = a
                    break
        if not chosen:
            for a in archs:
                if a[0] == "armv6":
                    chosen = a
                    break
        if not chosen and archs:
            chosen = archs[0]

        if not chosen:
            raise RuntimeError("No ARM slice found in the FAT binary")

        slice_offset = chosen[3]
        slice_size = chosen[4]
        detected_arch = chosen[0]
        d = raw_data[slice_offset:slice_offset + slice_size]
    else:
        d = raw_data

    magic, cpu, sub, ftype, ncmds, _sz, flags = struct.unpack_from('<7I', d, 0)
    if magic != 0xFEEDFACE:
        raise RuntimeError(f"Expected a 32-bit Mach-O (magic 0xFEEDFACE), got 0x{magic:08X}")
    if ftype != 2:
        print(f"[!] Warning: Mach-O ftype={ftype} (expected 2 = MH_EXECUTE)")

    if cpu == CPU_TYPE_ARM:
        if sub == CPU_SUBTYPE_ARM_V6:
            detected_arch = "armv6"
        elif sub == CPU_SUBTYPE_ARM_V7:
            detected_arch = "armv7"
        elif sub == CPU_SUBTYPE_ARM_V7S:
            detected_arch = "armv7s"
        else:
            detected_arch = f"arm(sub={sub})"

    segs, sects, symtab, dysym = [], [], None, None
    cryptid = 0
    dyld_info = None
    off = 28
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<2I', d, off)
        if cmd == LC_SEGMENT:
            name = d[off + 8:off + 24].rstrip(b'\0').decode('latin1', errors='ignore')
            vmaddr, vmsize, fileoff, filesize, _mp, _ip, nsects, _f = struct.unpack_from('<8I', d, off + 24)
            segs.append(dict(name=name, vmaddr=vmaddr, vmsize=vmsize, fileoff=fileoff, filesize=filesize))
            so = off + 56
            for _ in range(nsects):
                sn = d[so:so + 16].rstrip(b'\0').decode('latin1', errors='ignore')
                gn = d[so + 16:so + 32].rstrip(b'\0').decode('latin1', errors='ignore')
                addr, ssize, soff, _al, _ro, _nr, sflags, r1, r2 = struct.unpack_from('<9I', d, so + 32)
                sects.append(dict(seg=gn, name=sn, addr=addr, size=ssize, offset=soff,
                                  type=sflags & 0xFF, r1=r1))
                so += 68
        elif cmd == LC_SYMTAB:
            symtab = struct.unpack_from('<4I', d, off + 8)
        elif cmd == LC_DYSYMTAB:
            dysym = struct.unpack_from('<18I', d, off + 8)
        elif cmd == LC_ENCRYPTION_INFO:
            cryptoff, cryptsize, cryptid = struct.unpack_from('<3I', d, off + 8)
        elif cmd in (LC_DYLD_INFO, LC_DYLD_INFO_ONLY):
            dyld_info = struct.unpack_from('<10I', d, off + 8)
        off += size

    global DYLD_INFO
    DYLD_INFO = dyld_info
    return d, segs, sects, symtab, dysym, detected_arch, cryptid


DYLD_INFO = None


def dyld_rebases(d, segs):
    """Exact rebase list from LC_DYLD_INFO rebase opcodes (iOS 4.3+ / PIE executables)."""
    off, size = DYLD_INFO[0], DYLD_INFO[1]
    b, i, seg_addr, a, out = d[off:off + size], 0, 0, 0, []

    def uleb():
        nonlocal i
        r = sh = 0
        while True:
            x = b[i]
            i += 1
            r |= (x & 0x7F) << sh
            sh += 7
            if x < 0x80:
                return r
    while i < len(b):
        x = b[i]
        i += 1
        op, imm = x & 0xF0, x & 0x0F
        if op == 0x00:
            break
        elif op == 0x10:  # SET_TYPE_IMM (pointer)
            pass
        elif op == 0x20:  # SET_SEGMENT_AND_OFFSET_ULEB
            a = segs[imm]['vmaddr'] + uleb()
        elif op == 0x30:  # ADD_ADDR_ULEB
            a = (a + uleb()) & 0xFFFFFFFF
        elif op == 0x40:  # ADD_ADDR_IMM_SCALED
            a += imm * 4
        elif op == 0x50:  # DO_REBASE_IMM_TIMES
            for _ in range(imm):
                out.append(a)
                a += 4
        elif op == 0x60:  # DO_REBASE_ULEB_TIMES
            for _ in range(uleb()):
                out.append(a)
                a += 4
        elif op == 0x70:  # DO_REBASE_ADD_ADDR_ULEB
            out.append(a)
            a += 4 + uleb()
        elif op == 0x80:  # DO_REBASE_ULEB_TIMES_SKIPPING_ULEB
            n, skip = uleb(), uleb()
            for _ in range(n):
                out.append(a)
                a += 4 + skip
        else:
            raise SystemExit('unknown rebase opcode 0x%02X' % x)
    return out


def main():
    if len(sys.argv) < 3:
        print("Usage: python3 -I macho_prep.py <Executable> <rebase.bin> [--report report.txt] [--arch armv7|armv6]")
        sys.exit(1)

    src, out = sys.argv[1], sys.argv[2]
    report = sys.argv[sys.argv.index('--report') + 1] if '--report' in sys.argv else None
    preferred_arch = sys.argv[sys.argv.index('--arch') + 1] if '--arch' in sys.argv else None

    d, segs, sects, symtab_cmd, dysym, detected_arch, cryptid = parse(src, preferred_arch)

    print(f"[*] Binary: {src}")
    print(f"[*] Mach-O architecture: {detected_arch}")
    if cryptid != 0:
        print(f"[!] CRITICAL: the binary is ENCRYPTED with FairPlay DRM (cryptid = {cryptid})!")
        print(f"[!] It must be decrypted on an iOS device first (Clutch, frida-ios-dump or bfdecrypt).")
    else:
        print(f"[+] Binary is decrypted (cryptid = 0), ready to run.")

    if not symtab_cmd:
        raise RuntimeError("No symbol table found (LC_SYMTAB)")
    symoff, nsyms, stroff, _strsize = symtab_cmd

    lo = min(s['vmaddr'] for s in segs if s['vmsize'] and s['name'] != '__PAGEZERO')
    if DYLD_INFO and DYLD_INFO[1]:
        # Compressed link edit (DYLD_INFO): the rebase list is exact. Symbol pointer sections are left out (the
        # loader slides their local slots and overwrites the imported ones); binds are applied by macho.c.
        ptr = [(s['addr'], s['addr'] + s['size']) for s in sects if s['type'] in (S_NON_LAZY, S_LAZY)]
        rebase = sorted(set(a for a in dyld_rebases(d, segs) if not any(x <= a < y for x, y in ptr)))
        with open(out, 'wb') as f:
            f.write(struct.pack('<4sI', b'RBS1', len(rebase)))
            f.write(struct.pack(f'<{len(rebase)}I', *rebase))
        msg = f'Rebase (LC_DYLD_INFO opcodes, exact): {len(rebase)} words -> {out}'
        print(msg)
        if report:
            with open(report, 'w') as f:
                f.write(f'Binary: {src} ({detected_arch})\nFairPlay cryptid: {cryptid}\n{msg}\n')
        return
    hi = max(s['vmaddr'] + s['vmsize'] for s in segs if s['name'] != '__LINKEDIT')

    def read32(va):
        for s in segs:
            if s['vmaddr'] <= va < s['vmaddr'] + s['filesize']:
                return struct.unpack_from('<I', d, s['fileoff'] + va - s['vmaddr'])[0]
        return 0

    def sect_of(va):
        for s in sects:
            if s['addr'] <= va < s['addr'] + s['size']:
                return s
        return None

    # Defined symbols
    syms, names = [], []
    for i in range(nsyms):
        strx, ntype, nsect, ndesc, value = struct.unpack_from('<IBBhI', d, symoff + i * 12)
        idx_end = d.find(b'\0', stroff + strx)
        name = d[stroff + strx:idx_end].decode('latin1', errors='ignore') if idx_end != -1 else ""
        names.append(name)
        if ntype & N_STAB or (ntype & N_TYPE) != N_SECT:
            continue
        syms.append((value, bool(ndesc & N_ARM_THUMB_DEF), name))
    syms.sort()
    sym_addrs = [s[0] for s in syms]

    text_sect = next((s for s in sects if s['name'] == '__text'), None)
    func_entry = {}
    if text_sect:
        for a, thumb, n in syms:
            if text_sect['addr'] <= a < text_sect['addr'] + text_sect['size']:
                func_entry[a] = n
                func_entry[a | 1] = n

    stubs = next((s for s in sects if s['name'] in ('__symbol_stub4', '__symbol_stub', '__symbol_stub1')), None)
    if stubs:
        step = 12 if stubs['name'] == '__symbol_stub4' else 16
        for a in range(stubs['addr'], stubs['addr'] + stubs['size'], step):
            func_entry[a] = 'stub'

    def valid_target(v):
        if not (lo <= v < hi):
            return None
        s = sect_of(v & ~1)
        if s is None:
            return None
        if s['name'] in ('__text', '__symbol_stub4', '__symbol_stub'):
            return 'func' if v in func_entry else None
        if s['name'] in ('__cstring', '__ustring', '__objc_methname', '__objc_methtype', '__objc_classname'):
            ok = v == s['addr'] or (read32(v - 1) & 0xFF == 0 if s['name'] != '__ustring' else True)
            return 'cstr' if ok else None
        if v & 3 and s['name'] not in ('__const', '__data'):
            return None
        i = bisect.bisect_right(sym_addrs, v) - 1
        if i >= 0 and sym_addrs[i] == v:
            return 'sym'
        if s['type'] == S_ZEROFILL or s['name'] in ('__common', '__bss'):
            # A real pointer into the middle of a zero-fill object is aligned and close to its symbol.
            # Packed small integers (e.g. Sequence::CSingleRaceModeJob::label, u16 pairs 0x00090000) are not.
            return 'bss-interior' if i >= 0 and not v & 3 and v - sym_addrs[i] < 0x400 else None
        return 'interior' if v == s['addr'] or (i >= 0 and v - sym_addrs[i] < 0x10000) else None

    handled, imports = set(), Counter()
    local_ptr_slots = []
    if dysym:
        indirectsymoff, nindirect = dysym[12], dysym[13]
        extreloff, nextrel = dysym[14], dysym[15]
        for s in sects:
            if s['type'] in (S_NON_LAZY, S_LAZY):
                for i in range(s['size'] // 4):
                    idx = struct.unpack_from('<I', d, indirectsymoff + (s['r1'] + i) * 4)[0]
                    slot = s['addr'] + i * 4
                    handled.add(slot)
                    if idx & INDIRECT_LOCAL:
                        local_ptr_slots.append(slot)
                    elif not idx & INDIRECT_ABS:
                        if idx < len(names):
                            imports[names[idx]] += 1
        extrel_slots = []
        for i in range(nextrel):
            addr, info = struct.unpack_from('<iI', d, extreloff + i * 8)
            symnum = info & 0xFFFFFF
            va = addr
            extrel_slots.append((va, names[symnum] if symnum < len(names) else f"sym_{symnum}"))
            handled.add(va)
            if symnum < len(names):
                imports[names[symnum]] += 1
    else:
        extrel_slots = []

    rebase, stats, rejected, rejected_list = [], Counter(), Counter(), []
    scan = [s for s in sects if s['type'] != S_ZEROFILL and s['name'] not in ('__text', '__symbol_stub4', '__symbol_stub', '__cstring', '__ustring',
                                                                                    '__objc_methname', '__objc_methtype', '__objc_classname')
            and s['seg'] in ('__DATA', '__TEXT')]

    owner_ok, owner_bad, owner_hits, owner_words = Counter(), Counter(), {}, {}
    for s in scan:
        for va in range(s['addr'] + (-s['addr'] & 3), s['addr'] + s['size'] - 3, 4):
            if va in handled:
                continue
            v = read32(va)
            k = valid_target(v)
            owner = None
            if s['name'] in ('__data', '__const'):
                i = bisect.bisect_right(sym_addrs, va) - 1
                owner = syms[i][2] if i >= 0 and sym_addrs[i] >= s['addr'] else f'{s["seg"]}.{s["name"]}'
                if owner not in owner_words:
                    start = sym_addrs[i] if i >= 0 and sym_addrs[i] >= s['addr'] else s['addr']
                    end = sym_addrs[i + 1] if i + 1 < len(sym_addrs) else s['addr'] + s['size']
                    owner_words[owner] = max(1, (min(end, s['addr'] + s['size']) - start) // 4)
            if k:
                if owner:
                    owner_ok[owner] += 1
                    owner_hits.setdefault(owner, []).append((va, s['name'], k))
                else:
                    rebase.append(va)
                    stats[(s['name'], k)] += 1
            elif lo <= v < hi:
                rejected[s['name']] += 1
                rejected_list.append((va, v))
                if owner:
                    owner_bad[owner] += 1

    dropped = []
    sparse = []
    for owner, hits in owner_hits.items():
        # Big numeric tables (e.g. Is::CHuffman::Bin2huff) contain a few integers that happen to equal
        # code addresses. A real pointer table is dense; < 5% "pointers" in >= 64 words = data, not pointers.
        # C++ vtables / typeinfo / VTTs are always pointer tables: abstract classes have few internal pointers
        # because their pure virtual slots are imports (__cxa_pure_virtual), bound separately.
        is_cxx_table = owner.startswith(('__ZTV', '__ZTI', '__ZTT'))
        if not is_cxx_table and owner_words.get(owner, 0) >= 64 and len(hits) < 0.05 * owner_words[owner]:
            sparse.append((owner, len(hits), owner_words[owner]))
            continue
        if not is_cxx_table and owner_bad[owner] > owner_ok[owner]:
            dropped.append((owner, owner_ok[owner], owner_bad[owner]))
            # Keep targets that are real symbols
            for va, sn, k in hits:
                if k in ('sym', 'func', 'cstr'):
                    rebase.append(va)
                    stats[(sn, k)] += 1
            continue
        for va, sn, k in hits:
            rebase.append(va)
            stats[(sn, k)] += 1

    # Local (INDIRECT_SYMBOL_LOCAL) symbol pointer slots are slid by the loader itself (macho.c),
    # so they must NOT be in rebase.bin too (that would apply MACHO_SLIDE twice).

    if stubs and stubs['name'] == '__symbol_stub4':
        stub_lits = list(range(stubs['addr'] + 8, stubs['addr'] + stubs['size'], 12))
        valid_stubs = [a for a in stub_lits if read32(a - 8) == 0xE59FC000 and lo <= read32(a) < hi]
        rebase += valid_stubs
        stats[('__symbol_stub4', 'la_ptr')] = len(valid_stubs)

    rebase.sort()
    # Remove duplicates, if any
    rebase = sorted(list(set(rebase)))

    os.makedirs(os.path.dirname(os.path.abspath(out)) or '.', exist_ok=True)
    with open(out, 'wb') as f:
        f.write(struct.pack('<4sI', b'RBS1', len(rebase)))
        f.write(struct.pack(f'<{len(rebase)}I', *rebase))

    lines = [
        f'Binary: {src} ({detected_arch})',
        f'FairPlay cryptid: {cryptid} ({"ENCRYPTED" if cryptid else "decrypted"})',
        f'Image range: {lo:#x}-{hi:#x}',
        f'Rebase: {len(rebase)} words -> {out}',
    ]
    lines += [f'  {sn:20} {k:14} {n}' for (sn, k), n in sorted(stats.items())]
    lines += [f'Rejected (in range, no valid symbol): {dict(rejected)}']
    lines += [f'Numeric tables ignored (< 5% pointers): {len(sparse)}']
    lines += [f'  {o} hits={h} words={w}' for o, h, w in sorted(sparse, key=lambda x: -x[1])]
    lines += [f'Objects dropped (mixed tables): {len(dropped)}']
    for o, a, b in sorted(dropped, key=lambda x: -x[1])[:30]:
        lines.append(f'  {o} ok={a} bad={b}')
    lines += [f'External relocs: {len(extrel_slots)}; unique imports: {len(imports)}']
    lines += [f'  {n}' for n in sorted(imports)]

    print('\n'.join(lines[:len(stats) + 5]))
    if report:
        os.makedirs(os.path.dirname(os.path.abspath(report)) or '.', exist_ok=True)
        with open(report, 'w', encoding='utf-8') as f:
            f.write('\n'.join(lines) + '\n')
        print(f"[+] Full report saved to {report}")


if __name__ == '__main__':
    main()
