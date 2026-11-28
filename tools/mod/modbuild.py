#!/usr/bin/env python3
"""Build the gameplay mods and patch them into copies of the original files.

    python3 -B tools/mod/modbuild.py [-D NAME=VALUE ...] [--out DIR]

1. Compiles every xmod/**/*.c with the game's compiler (ee-gcc 2.96, -O2 -G0).
2. Generates `orig_<name>` stubs for the hooks in xmod/hooks.json: the two
   instructions the redirect overwrites, then a jump back into the original.
3. Links everything into one blob at CAVE_BASE (free RAM between the end of
   the executable's .bss and the overlay slot), resolving game symbols from
   config/symbols/<unit>.txt.
4. Writes patched copies of SLUS_204.69 and the OVL files to --out: the blob
   becomes a fifth PT_LOAD segment of SLUS_204.69, and each hooked function
   gets `j <mod function>; nop` over its first two instructions.

Nothing in the original layout moves, so every original pointer stays valid.
The originals come from the matching build's game directory and must pass
config/originals.json; outputs are never written over them.
"""
import argparse, hashlib, json, os, re, shutil, struct, subprocess, sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CAVE_BASE = 0x009A0000
CAVE_LIMIT = 0x00A00000
BSS_END = 0x0099D910
UNITS = ('main', 'ov01', 'ov02', 'ov10', 'ov11', 'ov12')
FILES = {'main': 'SLUS_204.69', 'ov01': 'OV01.OVL', 'ov02': 'OV02.OVL',
         'ov10': 'OV10.OVL', 'ov11': 'OV11.OVL', 'ov12': 'OV12.OVL'}


def die(msg):
    sys.exit(f'modbuild: {msg}')


def local_config():
    p = ROOT / 'config/toolchain-local.json'
    cfg = json.loads(p.read_text()) if p.is_file() else {}
    tc = Path(os.environ.get('XENO_TOOLCHAIN_DIR') or cfg.get('toolchain_root') or ROOT / '.work/toolchains')
    game = Path(os.environ.get('XENO_GAME_DIR') or cfg.get('game_dir') or ROOT / 'game/extracted-iso')
    return tc, game


def load_symbols():
    """{unit: {name: addr}} from config/symbols/<unit>.txt (functions and data)."""
    out = {}
    rx = re.compile(r'^\s*([A-Za-z_.$][\w.$]*)\s*=\s*(0x[0-9A-Fa-f]+)\s*;(.*)$')
    for unit in UNITS:
        syms = {}
        for line in (ROOT / f'config/symbols/{unit}.txt').read_text().splitlines():
            m = rx.match(line)
            if m:
                size = re.search(r'size:(0x[0-9A-Fa-f]+|\d+)', m.group(3))
                syms[m.group(1)] = (int(m.group(2), 16), int(size.group(1), 0) if size else None)
        out[unit] = syms
    return out


# ---------------------------------------------------------------- ELF helpers
class Elf:
    def __init__(self, data):
        self.data = bytearray(data)
        if self.data[:4] != b'\x7fELF':
            die('not an ELF file')
        (self.phoff,) = struct.unpack_from('<I', self.data, 0x1C)
        (self.phentsize, self.phnum) = struct.unpack_from('<HH', self.data, 0x2A)

    def segments(self):
        for i in range(self.phnum):
            off = self.phoff + i * self.phentsize
            yield i, struct.unpack_from('<8I', self.data, off)

    def file_offset(self, addr, lo=0, hi=0xFFFFFFFF):
        """File offset of a loaded address, searching LOAD segments whose
        vaddr lies in [lo, hi)."""
        for _, (ptype, offset, vaddr, _paddr, filesz, _memsz, _flags, _align) in self.segments():
            if ptype == 1 and lo <= vaddr < hi and vaddr <= addr < vaddr + filesz:
                return offset + (addr - vaddr)
        return None

    def add_load(self, vaddr, blob):
        slot = self.phoff + self.phnum * self.phentsize
        first_data = min(seg[1] for _, seg in self.segments() if seg[1])
        if slot + self.phentsize > first_data or any(self.data[slot:slot + self.phentsize]):
            die('no free program header slot in SLUS_204.69')
        offset = (len(self.data) + 0xFFF) & ~0xFFF
        self.data.extend(b'\0' * (offset - len(self.data)))
        self.data.extend(blob)
        struct.pack_into('<8I', self.data, slot, 1, offset, vaddr, vaddr, len(blob), len(blob), 7, 0x1000)
        self.phnum += 1
        struct.pack_into('<H', self.data, 0x2C, self.phnum)


# ----------------------------------------------------- instruction safety
def is_control_transfer(w):
    op = w >> 26
    if op in (0x02, 0x03) or 0x04 <= op <= 0x07 or 0x14 <= op <= 0x17 or op == 0x01:
        return True
    if op == 0 and (w & 0x3F) in (0x08, 0x09):
        return True
    if op in (0x10, 0x11, 0x12) and ((w >> 21) & 0x1F) == 0x08:  # COPz branch
        return True
    return False


def branch_target(w, pc):
    op = w >> 26
    if op == 0x01 or 0x04 <= op <= 0x07 or 0x14 <= op <= 0x17 or (
            op in (0x10, 0x11, 0x12) and ((w >> 21) & 0x1F) == 0x08):
        imm = w & 0xFFFF
        if imm & 0x8000:
            imm -= 0x10000
        return (pc + 4 + (imm << 2)) & 0xFFFFFFFF
    if op in (0x02, 0x03):
        return ((pc + 4) & 0xF0000000) | ((w & 0x03FFFFFF) << 2)
    return None


def check_hookable(code, start, size, name, wrap):
    """A replaced function (no orig stub) never runs again, so only a wrapped
    one has to keep its first two instructions movable."""
    if not wrap:
        if size is not None and size < 8:
            die(f'{name}: shorter than the 8-byte redirect')
        return
    w0, w1 = struct.unpack_from('<2I', code, 0)
    if is_control_transfer(w0) or is_control_transfer(w1):
        die(f'{name}: its first two instructions contain a branch or jump; it cannot be wrapped')
    if size:
        for i in range(0, size, 4):
            t = branch_target(struct.unpack_from('<I', code, i)[0], start + i)
            if t in (start, start + 4):
                die(f'{name}: the function branches back to its own first instructions; it cannot be wrapped')


def j_insn(target):
    if target & 3 or (target & 0xF0000000) != 0:
        die(f'jump target {target:#x} out of range')
    return 0x08000000 | (target >> 2)


# --------------------------------------------------------------- the build
def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode != 0 or r.stderr.strip():
        sys.stderr.write(r.stdout + r.stderr)
        if r.returncode != 0:
            die('command failed: ' + ' '.join(map(str, cmd)))
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('-D', action='append', default=[], help='extra preprocessor define for mod code')
    ap.add_argument('--out', default=str(ROOT / 'build/xmod'))
    a = ap.parse_args()

    tc, game = local_config()
    cc = tc / 'ee-gcc2.96-realconv-lp7-fsv12-v1/bin'
    asm = tc / 'ee-legacy-binutils-la29-vsqrt-nolabel-laimm-v1/bin/ee-as'
    bin_prefix = tc / 'ee-binutils/bin/mips64r5900el-ps2-elf-'
    out = Path(a.out)
    obj_dir = out / 'obj'
    shutil.rmtree(out, ignore_errors=True)
    obj_dir.mkdir(parents=True)

    # originals, verified against the tracked manifest
    manifest = json.loads((ROOT / 'config/originals.json').read_text())
    want = {}
    for entry in json.dumps(manifest) and _walk(manifest):
        want[entry[0]] = entry[1]
    originals = {}
    for unit, fname in FILES.items():
        data = (game / fname).read_bytes()
        h = hashlib.sha256(data).hexdigest()
        if fname in want and want[fname] != h:
            die(f'{fname} is not the original (sha256 {h})')
        originals[unit] = data

    syms = load_symbols()
    hooks = json.loads((ROOT / 'xmod/hooks.json').read_text())['hooks']

    # 1. compile
    env = {'PATH': '/usr/bin:/bin', 'LC_ALL': 'C'}
    objs = []
    for src in sorted((ROOT / 'xmod').rglob('*.c')):
        rel = src.relative_to(ROOT / 'xmod')
        s_file = obj_dir / (str(rel).replace('/', '__')[:-2] + '.s')
        o_file = s_file.with_suffix('.o')
        run([str(cc / 'ee-gcc'), f'-B{cc}/', '-nostdinc', '-fno-builtin', '-fno-common', '-O2', '-G0',
             '-Wall', '-I', str(ROOT / 'xmod/include'), '-I', str(ROOT / 'include'), *[f'-D{d}' for d in a.D],
             '-S', str(src), '-o', str(s_file)], env=env)
        run([str(asm), '-EL', '-m5900', '-mabi=eabi', '-G0', '-o', str(o_file), str(s_file)], env=env)
        objs.append(o_file)

    # 2. stubs and redirects
    stub_lines = ['\t.set noreorder', '\t.set noat', '\t.text']
    redirects = []
    for h in hooks:
        unit, target = h['unit'], h['target']
        if target not in syms[unit]:
            die(f'{unit}: no symbol {target}')
        addr, size = syms[unit][target]
        elf = Elf(originals[unit])
        lo, hi = (0, 0x00A00000) if unit == 'main' else (0x00A00000, 0x01000000)
        off = elf.file_offset(addr, lo, hi)
        if off is None:
            die(f'{unit}: {target} at {addr:#x} is not in a loaded segment')
        code = bytes(elf.data[off:off + (size or 8)])
        check_hookable(code, addr, size, target, bool(h.get('orig')))
        w0, w1 = struct.unpack_from('<2I', code, 0)
        if h.get('orig'):
            stub_lines += [f'\t.globl {h["orig"]}', f'\t.align 2', f'{h["orig"]}:',
                           f'\t.word 0x{w0:08X}', f'\t.word 0x{w1:08X}',
                           f'\t.word 0x{j_insn(addr + 8):08X}', '\t.word 0x00000000']
        redirects.append((unit, target, addr, w0, w1, h['with']))
    stub_s = obj_dir / 'hook_stubs.s'
    stub_s.write_text('\n'.join(stub_lines) + '\n')
    stub_o = obj_dir / 'hook_stubs.o'
    run([str(asm), '-EL', '-m5900', '-mabi=eabi', '-G0', '-o', str(stub_o), str(stub_s)], env=env)
    objs.append(stub_o)

    # 3. link: MAIN symbols plus overlay symbols (plain when unique, ovNN__name always)
    defs, seen = {}, {}
    for name, (addr, _s) in syms['main'].items():
        defs[name] = addr
    for unit in UNITS[1:]:
        for name, (addr, _s) in syms[unit].items():
            defs[f'{unit}__{name}'] = addr
            seen.setdefault(name, set()).add(unit)
    for unit in UNITS[1:]:
        for name, (addr, _s) in syms[unit].items():
            if len(seen[name]) == 1 and name not in syms['main']:
                defs[name] = addr
    mod_defined = set()
    for o in objs:
        nm = run([f'{bin_prefix}nm', '--defined-only', str(o)]).stdout
        mod_defined |= {l.split()[-1] for l in nm.splitlines() if l.strip()}
    sym_ld = obj_dir / 'game_symbols.ld'
    sym_ld.write_text(''.join(f'{n} = 0x{v:08X};\n' for n, v in sorted(defs.items())
                              if n not in mod_defined and re.match(r'^[A-Za-z_][\w]*$', n)))
    link_ld = obj_dir / 'xmod.ld'
    link_ld.write_text(f'''SECTIONS
{{
    . = 0x{CAVE_BASE:08X};
    .xmod : {{
        xmod_start = .;
        *(.text .text.*)
        *(.rodata .rodata.* .rdata)
        *(.data .data.* .sdata .sdata.* .lit4 .lit8)
        *(.sbss .sbss.* .bss .bss.* COMMON .scommon)
        . = ALIGN(16);
        xmod_end = .;
    }}
    /DISCARD/ : {{ *(.reginfo) *(.mdebug*) *(.comment) *(.pdr) *(.gnu.attributes) *(.MIPS.*) *(.note*) }}
}}
''')
    elf_out = out / 'xmod.elf'
    run([f'{bin_prefix}ld', '-EL', '-m', 'elf32lr5900', '--no-undefined', '-e', 'xmod_start',
         '-T', str(sym_ld), '-T', str(link_ld), '-Map', str(out / 'xmod.map'), '-o', str(elf_out),
         *map(str, objs)])
    blob_path = out / 'xmod.bin'
    run([f'{bin_prefix}objcopy', '-O', 'binary', '-j', '.xmod', str(elf_out), str(blob_path)])
    blob = blob_path.read_bytes()
    if CAVE_BASE + len(blob) > CAVE_LIMIT:
        die(f'mod code is {len(blob)} bytes, more than the {CAVE_LIMIT - CAVE_BASE} free')
    nm = run([f'{bin_prefix}nm', str(elf_out)]).stdout
    linked = {l.split()[-1]: int(l.split()[0], 16) for l in nm.splitlines() if len(l.split()) == 3}

    # 4. patch copies
    patched = {u: Elf(d) for u, d in originals.items()}
    report = []
    for unit, target, addr, w0, w1, with_name in redirects:
        if with_name not in linked:
            die(f'{with_name} (hook for {target}) is not defined by the mod code')
        dest = linked[with_name]
        places = [(unit, 0, 0x00A00000) if unit == 'main' else (unit, 0x00A00000, 0x01000000)]
        if unit == 'ov02':  # OV02 is also embedded in SLUS_204.69 as its third LOAD segment
            places.append(('main', 0x00A00000, 0x01000000))
        for file_unit, lo, hi in places:
            elf = patched[file_unit]
            off = elf.file_offset(addr, lo, hi)
            if struct.unpack_from('<2I', elf.data, off) != (w0, w1):
                die(f'{FILES[file_unit]}: unexpected bytes at {target}')
            struct.pack_into('<2I', elf.data, off, j_insn(dest), 0)
        report.append(dict(unit=unit, target=target, address=f'{addr:#010x}', redirect_to=with_name,
                           mod_address=f'{dest:#010x}'))
    patched['main'].add_load(CAVE_BASE, blob)

    for unit, fname in FILES.items():
        (out / fname).write_bytes(patched[unit].data)
    summary = dict(cave_base=f'{CAVE_BASE:#010x}', cave_size=len(blob), cave_free=CAVE_LIMIT - CAVE_BASE - len(blob),
                   defines=a.D, hooks=report,
                   outputs={f: hashlib.sha256((out / f).read_bytes()).hexdigest() for f in FILES.values()})
    (out / 'xmod.json').write_text(json.dumps(summary, indent=1) + '\n')
    print(json.dumps(summary, indent=1))


def _walk(node):
    """(file name, sha256) pairs anywhere in config/originals.json."""
    if isinstance(node, dict):
        name = node.get('name') or node.get('file') or node.get('path')
        sha = node.get('sha256')
        if isinstance(name, str) and isinstance(sha, str):
            yield (Path(name).name, sha)
        for v in node.values():
            yield from _walk(v)
    elif isinstance(node, list):
        for v in node:
            yield from _walk(v)


if __name__ == '__main__':
    main()
