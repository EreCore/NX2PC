#!/usr/bin/env python3
"""Load-time checks of an NRO's ELF that neither the sandbox nor QEMU can see.

The NRO loader maps the three segments with their final permissions (text R-X,
rodata R--, data RW-) and only then does libounce's start code (__nx_dynamic)
apply the relocations it finds through .dynamic (DT_RELR, DT_RELA). A
relocation whose target lies in a segment without W writes to read-only memory
before main(): a data abort that takes the whole host game down and leaves no
log. NX2PC 0.1.0 and 0.2.0 had 9790 of them (LKL's .rodata).

What the start code does, and so what is checked (from .dynamic, as it does):
  1. DT_RELR and DT_RELA targets lie in a PT_LOAD segment with PF_W
  2. DT_RELA holds only R_AARCH64_RELATIVE / NONE (anything else aborts
     before main); no DT_REL, DT_JMPREL or TEXTREL (never applied)
  3. no SHF_WRITE section inside a segment without PF_W
  4. [__relro_start, __data_start) - made read-only after relocation - holds
     only what is written at relocation time (init/fini arrays, .data.rel.ro,
     .dynamic, .got); no other writable section there
  5. exactly the NRO's three PT_LOAD segments, none RWX
  6. INIT_ARRAY entries (with their relocated values) point into the code

Usage: check-elf.py <elf> [...]   exit 0 = all OK
"""
import struct
import sys

from elftools.elf.elffile import ELFFile
from elftools.elf.constants import SH_FLAGS

PF_X, PF_W = 1, 2
R_AARCH64_NONE, R_AARCH64_RELATIVE = 0, 1027
RELRO_OK = ('.init_array', '.fini_array', '.preinit_array', '.data.rel.ro', '.dynamic', '.got', '.got.plt')


def relr_targets(data):
    out, base = [], 0
    for x in struct.unpack('<%dQ' % (len(data) // 8), data):
        if x & 1 == 0:
            out.append(x)
            base = x + 8
        else:
            bits, i = x >> 1, 0
            while bits:
                if bits & 1:
                    out.append(base + i * 8)
                bits >>= 1
                i += 1
            base += 63 * 8
    return out


def read_va(e, va, size):
    for seg in e.iter_segments():
        if seg['p_type'] == 'PT_LOAD' and seg['p_vaddr'] <= va and va + size <= seg['p_vaddr'] + seg['p_filesz']:
            e.stream.seek(seg['p_offset'] + va - seg['p_vaddr'])
            return e.stream.read(size)
    return None


def check(path):
    errors = []
    with open(path, 'rb') as f:
        e = ELFFile(f)
        loads = [(p['p_vaddr'], p['p_vaddr'] + p['p_memsz'], p['p_flags'])
                 for p in e.iter_segments() if p['p_type'] == 'PT_LOAD']
        if len(loads) != 3:
            errors.append('%d PT_LOAD segments, the NRO format has 3' % len(loads))
        for lo, hi, fl in loads:
            if fl & PF_W and fl & PF_X:
                errors.append('RWX segment %#x-%#x' % (lo, hi))

        def seg(a):
            for lo, hi, fl in loads:
                if lo <= a < hi:
                    return fl
            return None

        dyn = {}
        dsec = e.get_section_by_name('.dynamic')
        if dsec is None:
            errors.append('no .dynamic: the start code cannot relocate')
        else:
            for t in dsec.iter_tags():
                dyn.setdefault(t.entry.d_tag, t.entry.d_val)
        if dyn.get('DT_RELSZ'):
            errors.append('DT_REL present: libounce\'s start code does not apply it')
        if dyn.get('DT_PLTRELSZ'):
            errors.append('DT_JMPREL present: libounce\'s start code does not apply it')
        if 'DT_TEXTREL' in dyn:
            errors.append('DT_TEXTREL')
        if dyn.get('DT_FLAGS', 0) & 4:
            errors.append('DF_TEXTREL')

        targets = {}   # address -> addend (None: implicit, read from memory)
        if dyn.get('DT_RELRSZ'):
            data = read_va(e, dyn['DT_RELR'], dyn['DT_RELRSZ'])
            if data is None:
                errors.append('DT_RELR not readable')
            else:
                for a in relr_targets(data):
                    targets[a] = None
        if dyn.get('DT_RELASZ'):
            ent = dyn.get('DT_RELAENT', 24)
            data = read_va(e, dyn['DT_RELA'], dyn['DT_RELASZ'])
            if data is None:
                errors.append('DT_RELA not readable')
            else:
                bad_types = {}
                for off in range(0, len(data), ent):
                    r_offset, r_info, r_addend = struct.unpack_from('<QQq', data, off)
                    typ = r_info & 0xffffffff
                    if typ == R_AARCH64_NONE:
                        continue
                    if typ != R_AARCH64_RELATIVE:
                        bad_types[typ] = bad_types.get(typ, 0) + 1
                    targets[r_offset] = r_addend
                for typ, n in bad_types.items():
                    errors.append('%d RELA relocations of type %d: the start code aborts before main' % (n, typ))

        bad = [a for a in targets if seg(a) is not None and not seg(a) & PF_W]
        if bad:
            names = {}
            for s in e.iter_sections():
                if s['sh_addr']:
                    for a in bad:
                        if s['sh_addr'] <= a < s['sh_addr'] + s['sh_size']:
                            names[s.name] = names.get(s.name, 0) + 1
            errors.append('%d relocations write into read-only segments (%s)' % (
                len(bad), ', '.join('%s: %d' % kv for kv in sorted(names.items()))))
        outside = [a for a in targets if seg(a) is None]
        if outside:
            errors.append('%d relocation targets outside every segment' % len(outside))

        for s in e.iter_sections():
            if s['sh_flags'] & SH_FLAGS.SHF_ALLOC and s['sh_flags'] & SH_FLAGS.SHF_WRITE and s['sh_size']:
                fl = seg(s['sh_addr'])
                if fl is not None and not fl & PF_W:
                    errors.append('writable section %s in a read-only segment' % s.name)

        symtab = e.get_section_by_name('.symtab')
        syms = {}
        if symtab:
            for sym in symtab.iter_symbols():
                if sym.name in ('__relro_start', '__data_start'):
                    syms[sym.name] = sym['st_value']
        if len(syms) == 2:
            lo, hi = syms['__relro_start'], syms['__data_start']
            for s in e.iter_sections():
                if (s['sh_flags'] & SH_FLAGS.SHF_ALLOC and s['sh_size'] and lo <= s['sh_addr'] < hi
                        and not s.name.startswith(RELRO_OK)):
                    errors.append('section %s lies in RELRO (read-only after relocation)' % s.name)
        else:
            errors.append('no __relro_start/__data_start symbols: RELRO not checked')

        if dyn.get('DT_INIT_ARRAYSZ'):
            ia, n = dyn['DT_INIT_ARRAY'], dyn['DT_INIT_ARRAYSZ'] // 8
            raw = read_va(e, ia, n * 8) or b''
            for i in range(n):
                a = ia + i * 8
                fn = targets.get(a)
                if fn is None:
                    fn = struct.unpack_from('<Q', raw, i * 8)[0] if len(raw) >= (i + 1) * 8 else 0
                fl = seg(fn)
                if fl is None or not fl & PF_X:
                    errors.append('init_array entry %d = %#x not in the code segment' % (i, fn))
        print('%s: %d PT_LOAD, %d relocations, %d init functions' % (
            path, len(loads), len(targets), dyn.get('DT_INIT_ARRAYSZ', 0) // 8))
    for msg in errors:
        print('  ERROR: ' + msg)
    return not errors


if __name__ == '__main__':
    ok = all([check(p) for p in sys.argv[1:]])
    print('check-elf: ' + ('OK' if ok else 'FAILED'))
    sys.exit(0 if ok else 1)
