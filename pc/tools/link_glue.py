#!/usr/bin/env python3
"""Link glue for the PC build: make six separately-linked PS2 images one program.

    link_glue.py --out-dir build-pc/ovl build-pc/main.r.o build-pc/ov01.r.o ...

On the PS2 every unit is linked on its own, overlays at the same address, and
units reach each other's code and data through absolute addresses
(config/symbols/*.txt, build/<unit>/*aliases*.ld).  The PC build links all of
them into one executable, so this script:

  1. Address aliases.  A name the C code uses for an address inside another
     object (`cullingExistFlag` = a word inside a static array, `D_004ADE80`,
     `UmnDataBaseStateData = SaveData + 66140`) is located in the PS2 ELF of
     the owning unit, its containing symbol and offset found, and the same
     name added to the PC unit object at that symbol + offset
     (objcopy --add-symbol).  Struct layouts are identical on i386 (32-bit
     pointers, -malign-double, EE long rewritten), so offsets carry over.
  2. Overlay calls.  MAIN calls overlay functions by address (func_00A1A2E8).
     Each becomes an i386 tail-jump thunk (build-pc/ovl/ovl_thunks.S) to the
     overlay function at that address; when several overlays have a function
     there, the thunk dispatches on pc_ovl_current (the overlay the game last
     "loaded", set by the pc/ platform layer).
  3. Duplicate globals between units are made local to the overlay that has
     its own copy (on the PS2 an overlay's own definition wins).

Everything it could not resolve is left undefined for the platform layer and
listed in build-pc/ovl/link_glue.json.
"""
import argparse
import bisect
import json
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
UNITS = ['main', 'ov01', 'ov02', 'ov10', 'ov11', 'ov12']
# defined by the pc/ platform layer even though the PS2 image has them as data
PLATFORM_OWNED = {'_impure_ptr', '_gp'}
OVL_IDS = {'ov01': 1, 'ov02': 2, 'ov10': 10, 'ov11': 11, 'ov12': 12}

_RE_TXT = re.compile(r'^\s*([A-Za-z_][\w.$]*)\s*=\s*(0x[0-9A-Fa-f]+)\s*;')
_RE_PROVIDE_ABS = re.compile(r'PROVIDE\(\s*"?([\w.$]+)"?\s*=\s*(0x[0-9A-Fa-f]+)\s*\)')
_RE_PROVIDE_REL = re.compile(r'PROVIDE\(\s*"?([\w.$]+)"?\s*=\s*"?([\w.$]+)"?\s*\+\s*(\w+)\s*\)')
_RE_ADDRNAME = re.compile(r'^(?:func|D|jtbl|lbl)_([0-9A-Fa-f]{1,8})$')


def run(cmd):
    return subprocess.run(cmd, check=True, capture_output=True, text=True).stdout


def readelf_syms(path):
    """[(name, value, size, type, bind, ndx, file)] from readelf -sW."""
    out = []
    cur_file = None
    for line in run(['readelf', '-sW', path]).splitlines():
        parts = line.split()
        if len(parts) < 7 or not parts[0].rstrip(':').isdigit():
            continue
        _, value, size, typ, bind, _vis, ndx = parts[:7]
        name = parts[7] if len(parts) > 7 else ''
        if typ == 'FILE':
            cur_file = name
            continue
        try:
            size_i = int(size, 0) if size.startswith('0x') else int(size)
        except ValueError:
            size_i = 0
        out.append((name, int(value, 16), size_i, typ, bind, ndx, cur_file))
    return out


def readelf_sections(path):
    secs = {}
    for line in run(['readelf', '-SW', path]).splitlines():
        m = re.match(r'\s*\[\s*(\d+)\]\s+(\S+)', line)
        if m:
            secs[m.group(1)] = m.group(2)
    return secs


class Ps2Unit:
    def __init__(self, unit):
        self.unit = unit
        elf = os.path.join(ROOT, 'build', unit, 'build', f'{unit}.elf')
        self.syms = []
        if os.path.exists(elf):
            for (name, val, size, typ, bind, ndx, f) in readelf_syms(elf):
                if ndx in ('UND', 'ABS') or not name or typ in ('SECTION',):
                    continue
                self.syms.append((val, size, name, typ, bind, f))
        self.syms.sort()
        self.addrs = [s[0] for s in self.syms]
        self.sections = []          # (vaddr, size, name, file offset, type)
        self.elf = elf
        if os.path.exists(elf):
            self._read_sections(elf)
        self.by_name = {}
        for s in self.syms:
            self.by_name.setdefault(s[2], s)

    def _read_sections(self, elf):
        import struct
        with open(elf, 'rb') as fh:
            data = fh.read()
        self._data = data
        shoff = struct.unpack_from('<I', data, 0x20)[0]
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x2e)
        hdrs = [struct.unpack_from('<IIIIIIIIII', data, shoff + k * shentsize) for k in range(shnum)]
        strtab = hdrs[shstrndx]
        for h in hdrs:
            nm = data[strtab[4] + h[0]:].split(b'\0', 1)[0].decode()
            if h[3] and h[5] and (h[2] & 2):        # SHF_ALLOC with an address
                self.sections.append((h[3], h[5], nm, h[4], h[1]))

    def section_of(self, addr):
        for (va, size, nm, off, typ) in self.sections:
            if va <= addr < va + size:
                return (va, size, nm, off, typ)
        return None

    def read(self, addr, n):
        sec = self.section_of(addr)
        if not sec:
            return None
        va, size, nm, off, typ = sec
        n = min(n, va + size - addr)
        if typ == 8:                                  # SHT_NOBITS
            return bytes(n)
        return self._data[off + addr - va: off + addr - va + n]

    def containing(self, addr):
        """Preceding symbols (sym, offset), nearest first (sizes are often 0)."""
        res = []
        i = bisect.bisect_right(self.addrs, addr) - 1
        while i >= 0 and addr - self.syms[i][0] < 0x40000 and len(res) < 64:
            res.append((self.syms[i], addr - self.syms[i][0]))
            i -= 1
        return res

    def at(self, addr, typ=None):
        i = bisect.bisect_left(self.addrs, addr)
        out = []
        while i < len(self.syms) and self.syms[i][0] == addr:
            if typ is None or self.syms[i][3] == typ:
                out.append(self.syms[i])
            i += 1
        return out


def load_addresses():
    """name -> [(unit, address)] from the symbol files and alias scripts."""
    addrs = {}
    rel = {}

    def add(name, unit, a):
        addrs.setdefault(name, [])
        if (unit, a) not in addrs[name]:
            addrs[name].append((unit, a))

    for u in UNITS:
        p = os.path.join(ROOT, 'config', 'symbols', f'{u}.txt')
        if os.path.exists(p):
            for line in open(p):
                m = _RE_TXT.match(line)
                if m:
                    add(m.group(1), u, int(m.group(2), 16))
        vu = os.path.join(ROOT, 'config', 'symbols', f'{u}.vu0-symbols.ld')
        if os.path.exists(vu):
            for line in open(vu):
                m = _RE_TXT.match(line) or _RE_PROVIDE_ABS.search(line)
                if m:
                    add(m.group(1), u, int(m.group(2), 16))
        for fn in ('c_aliases.ld', 'scaffold_aliases.ld', 'aliases.ld', 'externals.ld'):
            p = os.path.join(ROOT, 'build', u, fn)
            if not os.path.exists(p):
                continue
            for line in open(p):
                m = _RE_PROVIDE_ABS.search(line)
                if m:
                    add(m.group(1), u, int(m.group(2), 16))
                    continue
                m = _RE_PROVIDE_REL.search(line)
                if m:
                    rel.setdefault(m.group(1), (u, m.group(2), int(m.group(3), 0)))
    return addrs, rel


class PcObj:
    def __init__(self, path):
        self.path = path
        self.secs = readelf_sections(path)
        self.syms = readelf_syms(path)
        self.defined = {}
        self.local = {}
        self.undef = set()
        for (name, val, size, typ, bind, ndx, f) in self.syms:
            if not name or typ in ('SECTION', 'FILE'):
                continue
            if ndx == 'UND':
                self.undef.add(name)
                continue
            if ndx in ('ABS', 'COM'):
                continue
            rec = (self.secs.get(ndx), val, size, typ, bind, f)
            if bind == 'LOCAL':
                self.local.setdefault(name, []).append(rec)
            else:
                self.defined[name] = rec

    def lookup(self, name, tu_file=None):
        if name in self.defined:
            return self.defined[name]
        loc = self.local.get(name)
        if loc and len(loc) == 1:
            return loc[0]
        if loc and tu_file:
            base = os.path.basename(tu_file).split('.')[0]
            hit = [r for r in loc if r[5] and os.path.basename(r[5]).split('.')[0] == base]
            if len(hit) == 1:
                return hit[0]
        return None


def unit_of_addr(a):
    return 'ovl' if a >= 0xA00000 else 'main'


def fnv64(b):
    h = 0xcbf29ce484222325
    for x in b:
        h = ((h ^ x) * 0x100000001b3) & 0xffffffffffffffff
    return h


class RetailFile:
    """The unit's original file (build/<unit>/build/<unit>.bin is byte-identical
    to it): its name on the disc and its PT_LOAD segments for vaddr -> offset."""
    def __init__(self, unit):
        import struct
        orig = json.load(open(os.path.join(ROOT, 'config', 'originals.json')))['units'][unit]
        self.name = orig['file']
        self.data = open(os.path.join(ROOT, 'build', unit, 'build', f'{unit}.bin'), 'rb').read()
        d = self.data
        phoff = struct.unpack_from('<I', d, 0x1c)[0]
        phentsize, phnum = struct.unpack_from('<HH', d, 0x2a)
        self.segs = []
        for k in range(phnum):
            typ, off, va, _pa, filesz = struct.unpack_from('<IIIII', d, phoff + k * phentsize)
            if typ == 1:
                self.segs.append((va, filesz, off))

    def offset(self, addr, n):
        for (va, sz, off) in self.segs:
            if va <= addr and addr + n <= va + sz:
                return off + addr - va
        return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out-dir', required=True)
    ap.add_argument('objs', nargs='+')
    args = ap.parse_args()
    os.chdir(ROOT)
    os.makedirs(args.out_dir, exist_ok=True)
    objs = {}
    for p in args.objs:
        u = os.path.basename(p).split('.')[0]
        objs[u] = PcObj(p)
    ps2 = {u: Ps2Unit(u) for u in UNITS}
    addrs, rel = load_addresses()

    all_defined = {}
    for u, o in objs.items():
        for n in o.defined:
            all_defined.setdefault(n, []).append(u)

    report = {'aliases': {}, 'thunks': {}, 'localized': {}, 'unresolved': {},
              'absolute': {}, 'copied_from_ps2': {}, 'missing_code': {}}
    absolute = {}
    copied = {}
    missing_code = {}
    named_addrs = sorted({a for lst in addrs.values() for (_, a) in lst})
    add_syms = {u: [] for u in objs}
    thunks = {}

    def place(name, unit, a):
        """Find name's container in unit's PS2 ELF and its PC counterpart."""
        for (sym, off) in ps2[unit].containing(a):
            sname = sym[2]
            if sname == name and not (unit in objs and name in objs[unit].local):
                continue
            rec = objs[unit].lookup(sname, sym[5]) if unit in objs else None
            if rec and rec[0] and rec[3] == 'OBJECT' and (off < rec[2] or off == 0):
                return (unit, rec[0], rec[1] + off, sname, off, rec[2])
        return None

    for u, o in objs.items():
        for name in sorted(o.undef):
            if name in all_defined:
                continue
            if name in report['aliases'] or name in thunks or name in PLATFORM_OWNED:
                continue
            cands = []
            m = _RE_ADDRNAME.match(name)
            if m:
                a = int(m.group(1), 16)
                if a >= 0xA00000:
                    cands = [(ou, a) for ou in OVL_IDS]
                else:
                    cands = [('main', a)]
            elif name in addrs:
                cands = addrs[name]
            elif name in rel:
                ru, base, off = rel[name]
                if base in ps2[ru].by_name:
                    cands = [(ru, ps2[ru].by_name[base][0] + off)]
            if not cands:
                continue
            # an overlay address named from MAIN may be any overlay's
            expanded = []
            for (cu, a) in cands:
                if a >= 0xA00000 and cu == 'main':
                    expanded += [(ou, a) for ou in OVL_IDS]
                elif a < 0xA00000 and cu != 'main':
                    expanded.append(('main', a))
                else:
                    expanded.append((cu, a))
            # code: thunk to function(s) at exactly that address
            funcs = []
            for (cu, a) in expanded:
                if cu not in objs:
                    continue
                for s in ps2[cu].at(a, 'FUNC'):
                    if objs[cu].lookup(s[2]) and s[2] != name and (cu, s[2]) not in funcs:
                        funcs.append((cu, s[2]))
                        break
            if funcs:
                # prefer the referencing overlay's own function
                own = [f for f in funcs if f[0] == u]
                thunks[name] = own if own else funcs
                continue
            if name.startswith('func_'):
                # code address with no function start in any unit (debug callers
                # of development-only overlays): a logging stub
                missing_code[name] = [f'{cu}:{a:#x}' for (cu, a) in expanded][:1]
                report['missing_code'][name] = missing_code[name]
                continue
            placed = None
            for (cu, a) in expanded:
                if cu == u or len(expanded) == 1 or cu == 'main':
                    placed = place(name, cu, a)
                    if placed:
                        break
            if not placed:
                for (cu, a) in expanded:
                    placed = place(name, cu, a)
                    if placed:
                        break
            if placed:
                pu, sec, val, base, off, _ = placed
                add_syms[pu].append((name, sec, val))
                report['aliases'][name] = f'{pu}:{base}+{off:#x}'
                continue
            secs = [(cu, a, ps2[cu].section_of(a)) for (cu, a) in expanded]
            if all(sec is None for (_, _, sec) in secs):
                # not inside any image: an integer constant spelled as a symbol
                absolute[name] = expanded[0][1]
                report['absolute'][name] = f'{expanded[0][1]:#x}'
                continue
            data_secs = [(cu, a, sec) for (cu, a, sec) in secs
                         if sec is not None and sec[2] not in ('.text',)]
            if data_secs:
                cu, a, sec = data_secs[0]
                k = bisect.bisect_right(named_addrs, a)
                nxt = named_addrs[k] if k < len(named_addrs) else sec[0] + sec[1]
                n = min(nxt - a, 0x10000, sec[0] + sec[1] - a)
                copied[name] = (ps2[cu].read(a, max(n, 4)), cu, a, sec[2])
                report['copied_from_ps2'][name] = f'{cu}:{a:#x} {sec[2]} {max(n, 4)} bytes'
                continue
            report['unresolved'][name] = [f'{cu}:{a:#x}' for (cu, a) in expanded]

    # localize duplicate globals in overlays
    localize = {u: [] for u in objs}
    for n, us in all_defined.items():
        if len(us) < 2:
            continue
        keep = 'main' if 'main' in us else sorted(us)[0]
        for u in us:
            if u != keep:
                localize[u].append(n)
        report['localized'][n] = {'kept': keep, 'local_in': [u for u in us if u != keep]}

    # thunks: a single target gets the address name as an alias symbol; several
    # targets get per-overlay aliases and a dispatcher on pc_ovl_current.
    S = ['/* Generated by pc/tools/link_glue.py: MAIN -> overlay calls by address. */',
         '\t.text']
    for name, funcs in sorted(thunks.items()):
        targets = []
        for (cu, fn) in funcs:
            rec = objs[cu].lookup(fn)
            if rec and rec[0]:
                targets.append((cu, fn, rec))
        if not targets:
            report['unresolved'][name] = [f'{cu}:{fn}' for cu, fn in funcs]
            continue
        report['thunks'][name] = [f'{cu}:{fn}' for cu, fn, _ in targets]
        if len(targets) == 1:
            cu, fn, rec = targets[0]
            add_syms[cu].append((name, rec[0], rec[1]))
            continue
        for (cu, fn, rec) in targets:
            add_syms[cu].append((f'_pcovl_{cu}_{name}', rec[0], rec[1]))
        S.append(f'\t.globl {name}\n\t.type {name},@function\n{name}:')
        S.append('\tmovl pc_ovl_current, %eax')
        for (cu, fn, rec) in targets[1:]:
            S.append(f'\tcmpl ${OVL_IDS.get(cu, 0)}, %eax\n\tje _pcovl_{cu}_{name}')
        S.append(f'\tjmp _pcovl_{targets[0][0]}_{name}')
        S.append(f'\t.size {name}, .-{name}')
    # write unit objects
    for u, o in objs.items():
        out = os.path.join(args.out_dir, f'{u}.o')
        cmd = ['objcopy']
        for (name, sec, val) in add_syms[u]:
            if u in OVL_IDS and sec in ('.data', '.bss'):
                sec = f'pc_{u}_{sec[1:]}'
            cmd += ['--add-symbol', f'{name}={sec}:{val:#x},global']
        for n in localize[u]:
            cmd += ['--localize-symbol', n]
        if u in OVL_IDS:
            # Own section names for the overlay's .data/.bss, so the linker
            # emits __start_/__stop_ symbols and the platform layer can reset
            # them when the game "loads" the overlay again (pc_ovl_reset).
            cmd += ['--rename-section', f'.data=pc_{u}_data,alloc,load,data,contents',
                    '--rename-section', f'.bss=pc_{u}_bss,alloc']
        cmd += [o.path, out]
        subprocess.run(cmd, check=True)

    S.append('\t.section .note.GNU-stack,"",@progbits')
    with open(os.path.join(args.out_dir, 'ovl_thunks.S'), 'w') as fh:
        fh.write('\n'.join(S) + '\n')
    with open(os.path.join(args.out_dir, 'abs_syms.ld'), 'w') as fh:
        fh.write('/* Generated by pc/tools/link_glue.py: integer constants spelled as symbols. */\n')
        for n, v in sorted(absolute.items()):
            fh.write(f'{n} = {v:#x};\n')
    with open(os.path.join(args.out_dir, 'ps2_data.c'), 'w') as fh:
        fh.write('/* Generated by pc/tools/link_glue.py: data the C sources name but only\n'
                 ' * the PS2 image holds (anonymous literals, scaffold data), copied byte for\n'
                 ' * byte. Pointers inside such data would still be PS2 addresses. */\n')
        fh.write('void pc_log(const char *fmt, ...);\n')
        for n, where in sorted(missing_code.items()):
            fh.write(f'/* {where[0]}: no function starts there in any retail unit */\n')
            fh.write(f'int {n}(void) {{ pc_log("call to missing overlay code {n} ({where[0]})"); return 0; }}\n')
        # No retail bytes in the program: arrays are zero and filled at start-up
        # from the unit's file on the user's disc (pc_retail_fill below).
        # ps2_data_full.c keeps the bytes for build-time tools (vu1gen) only.
        retail = {}
        fills = []
        full = ['/* Generated by pc/tools/link_glue.py: build-time copy WITH the retail bytes. */']
        for n, (b, cu, a, secname) in sorted(copied.items()):
            body = ', '.join(str(x) for x in b)
            full.append(f'unsigned char {n}[{len(b)}] __attribute__((aligned(16))) = {{ {body} }};')
            fh.write(f'/* {cu} {a:#010x} {secname} */\n')
            fh.write(f'unsigned char {n}[{len(b)}] __attribute__((aligned(16)));\n')
            if not any(b):
                continue
            if cu not in retail:
                retail[cu] = RetailFile(cu)
            off = retail[cu].offset(a, len(b))
            if off is None or retail[cu].data[off:off + len(b)] != b:
                sys.exit(f'link_glue: {n} ({cu}:{a:#x}) is not a plain run of {retail[cu].name}')
            fills.append((n, retail[cu].name, off, len(b), fnv64(b)))
        with open(os.path.join(args.out_dir, 'ps2_data_full.c'), 'w') as fx:
            fx.write('\n'.join(full) + '\n')
        fh.write('static const struct { unsigned char *dst; const char *file; unsigned int off, size;'
                 ' unsigned long long fnv; } pc_retail_fills[] = {\n')
        for (n, fname, off, size, h) in fills:
            fh.write(f'    {{ {n}, "{fname}", {off:#x}, {size}, {h:#018x}ull }},\n')
        fh.write('    { 0, 0, 0, 0, 0 }\n};\n')
        fh.write(RETAIL_FILL_C)
        # PS2 code address -> PC function, for code addresses the game computes
        # as integers (Title() returns overlay<<24 | entry address).
        code_map = []
        for u, o in objs.items():
            uid = OVL_IDS.get(u, 0)
            for (val, size, name, typ, bind, f) in ps2[u].syms:
                if typ != 'FUNC' or bind != 'GLOBAL' or name not in o.defined:
                    continue
                if name in localize[u] or len(all_defined.get(name, [u])) != 1:
                    continue
                if o.defined[name][3] != 'FUNC':
                    continue
                code_map.append((uid, val, name))
        code_map.sort()
        for (_, _, name) in code_map:
            fh.write(f'extern char {name}[];\n')
        fh.write('static const struct { unsigned char ovl; unsigned int ps2; void *pc; } pc_code_map[] = {\n')
        for (uid, val, name) in code_map:
            fh.write(f'    {{ {uid}, {val:#x}, {name} }},\n')
        fh.write('};\n')
        fh.write('''/* The PC function at PS2 code address `addr` (an overlay's own when the
 * address is in the overlay area), or 0. */
void *pc_code_ptr(int ovl, unsigned int addr)
{
    unsigned int i;

    for (i = 0; i < sizeof(pc_code_map) / sizeof(pc_code_map[0]); i++)
        if (pc_code_map[i].ps2 == addr && (addr < 0xA00000 ? pc_code_map[i].ovl == 0 : pc_code_map[i].ovl == ovl))
            return pc_code_map[i].pc;
    pc_log("pc_code_ptr: no function at PS2 address 0x%x (overlay %d)", addr, ovl);
    return 0;
}
''')
    with open(os.path.join(args.out_dir, 'link_glue.json'), 'w') as fh:
        json.dump(report, fh, indent=1, sort_keys=True)
    print(f'link_glue: {len(report["aliases"])} aliases, {len(report["thunks"])} thunks, '
          f'{len(report["absolute"])} absolute, {len(report["copied_from_ps2"])} copied, '
          f'{len(report["missing_code"])} missing code, '
          f'{len(report["localized"])} localized, {len(report["unresolved"])} unresolved',
          file=sys.stderr)


RETAIL_FILL_C = r'''
/* Fills pc_retail_fills from the game's own files in the user's disc image
 * (XENO_ISO, else XENO_ISO2, else game/disc.iso / game/disc1.iso) before main().
 * Every run is checked against its FNV-1a hash; a wrong or missing disc stops
 * the program with a message instead of running with empty microcode. */
#define _FILE_OFFSET_BITS 64        /* disc images are larger than 2 GB */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

static unsigned int pc_rf_le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned int)p[3] << 24; }

static int pc_rf_find(FILE *f, const char *want, unsigned int *lsn, unsigned int *size)
{
    unsigned char pvd[2048], *dir;
    unsigned int rl, rs, i;
    size_t wl = strlen(want);

    if (fseeko(f, (off_t)16 * 2048, SEEK_SET) || fread(pvd, 1, 2048, f) != 2048 || memcmp(pvd + 1, "CD001", 5))
        return 0;
    rl = pc_rf_le32(pvd + 156 + 2);
    rs = pc_rf_le32(pvd + 156 + 10);
    if (rs > (1u << 20) || !(dir = malloc(rs)))
        return 0;
    if (fseeko(f, (off_t)rl * 2048, SEEK_SET) || fread(dir, 1, rs, f) != rs) {
        free(dir);
        return 0;
    }
    for (i = 0; i < rs;) {
        unsigned int len = dir[i], nl;
        const char *nm;

        if (len == 0) {
            i = (i / 2048 + 1) * 2048;
            continue;
        }
        nl = dir[i + 32];
        nm = (const char *)dir + i + 33;
        /* exact name, or any boot executable for "SLUS_*" (Ep II disc 2 boots
         * SLUS_211.33, byte-identical to disc 1's SLUS_208.92) */
        if ((nl >= wl && !memcmp(nm, want, wl) && (nl == wl || nm[wl] == ';')) ||
            (!memcmp(want, "SLUS_", 5) && nl > 5 && !memcmp(nm, "SLUS_", 5) && *lsn == 0xffffffffu)) {
            *lsn = pc_rf_le32(dir + i + 2);
            *size = pc_rf_le32(dir + i + 10);
            if (nl >= wl && !memcmp(nm, want, wl)) {
                free(dir);
                return 1;
            }
        }
        i += len;
    }
    free(dir);
    return *lsn != 0xffffffffu;
}

static unsigned long long pc_rf_fnv(const unsigned char *p, unsigned int n)
{
    unsigned long long h = 0xcbf29ce484222325ull;

    while (n--)
        h = (h ^ *p++) * 0x100000001b3ull;
    return h;
}

static void pc_rf_fail(const char *iso, const char *what)
{
    fprintf(stderr, "xenosaga: %s\n  (disc image: %s)\n"
            "  This build reads parts of the game program from your own NTSC-U disc image.\n",
            what, iso ? iso : "none: set XENO_ISO");
    exit(3);
}

__attribute__((constructor)) static void pc_retail_fill(void)
{
    const char *cands[4], *iso = 0;
    FILE *f = 0;
    int k, i;

    cands[0] = getenv("XENO_ISO");
    cands[1] = getenv("XENO_ISO2");
    cands[2] = "game/disc.iso";
    cands[3] = "game/disc1.iso";
    if (!pc_retail_fills[0].dst || getenv("XENO_PC_NO_RETAIL_FILL"))
        return;
    for (k = 0; k < 4 && !f; k++)
        if (cands[k] && *cands[k] && (f = fopen(cands[k], "rb")))
            iso = cands[k];
    if (!f)
        pc_rf_fail(cands[0], "cannot open the disc image");
    for (i = 0; pc_retail_fills[i].dst; i++) {
        unsigned int lsn = 0xffffffffu, size = 0;

        if (!pc_rf_find(f, pc_retail_fills[i].file, &lsn, &size) ||
            pc_retail_fills[i].off + pc_retail_fills[i].size > size ||
            fseeko(f, (off_t)lsn * 2048 + pc_retail_fills[i].off, SEEK_SET) ||
            fread(pc_retail_fills[i].dst, 1, pc_retail_fills[i].size, f) != pc_retail_fills[i].size) {
            char msg[256];
            snprintf(msg, sizeof(msg), "%s is missing from the disc image (wrong game or disc?)", pc_retail_fills[i].file);
            pc_rf_fail(iso, msg);
        }
        if (pc_rf_fnv(pc_retail_fills[i].dst, pc_retail_fills[i].size) != pc_retail_fills[i].fnv) {
            char msg[256];
            snprintf(msg, sizeof(msg), "%s on this disc is not the NTSC-U release this port was built from", pc_retail_fills[i].file);
            pc_rf_fail(iso, msg);
        }
    }
    fclose(f);
}
'''


if __name__ == '__main__':
    main()
