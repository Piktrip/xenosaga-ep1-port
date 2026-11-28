"""Translate one R5900/VU0 GNU inline-asm statement into C (PC port).

The generated C operates on the emulated VU0 state `pc_vu0` and on
statement-local 128-bit GPR / FPU temporaries; helpers live in
pc/include/pc_ps2.h.  Labels become C labels, branches become gotos, and
branch delay slots are honoured inside `.set noreorder` regions.
"""
import re


class AsmTranslateError(Exception):
    pass


FIELD = {'x': 1, 'y': 2, 'z': 4, 'w': 8}
LANE = {'x': 0, 'y': 1, 'z': 2, 'w': 3}

_VF_RE = re.compile(r'^\$?vf(\d+)([xyzw]*)$')
_VI_RE = re.compile(r'^\$?vi(\d+)$')
_GPR_RE = re.compile(r'^\$(\d+)$')
_FPR_RE = re.compile(r'^\$f(\d+)$')
_OPN_RE = re.compile(r'^%(\d+)$|^%\[(\w+)\]$')
_MEM_RE = re.compile(r'^(.*)\((.+)\)$')
_LABEL_RE = re.compile(r'^(\w+):\s*(.*)$')

GPR_ABI = {'zero': 0, 'at': 1, 'v0': 2, 'v1': 3, 'a0': 4, 'a1': 5, 'a2': 6, 'a3': 7,
           't0': 8, 't1': 9, 't2': 10, 't3': 11, 't4': 12, 't5': 13, 't6': 14, 't7': 15,
           's0': 16, 's1': 17, 's2': 18, 's3': 19, 's4': 20, 's5': 21, 's6': 22, 's7': 23,
           't8': 24, 't9': 25, 'k0': 26, 'k1': 27, 'gp': 28, 'sp': 29, 'fp': 30, 'ra': 31}


def _split_args(s):
    out, cur, depth = [], '', 0
    for c in s:
        if c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
        if c == ',' and depth == 0:
            out.append(cur.strip())
            cur = ''
        else:
            cur += c
    if cur.strip():
        out.append(cur.strip())
    return out


def _mask(spec):
    m = 0
    for c in spec:
        m |= FIELD[c]
    return m


class Translator:
    def __init__(self, asm, uid):
        self.asm = asm
        self.uid = uid
        self.ops = []          # (kind, expr, is_in, is_out, name)
        self.gprs = set()
        self.fprs = set()
        self.need_fcc = False
        self.need_zero = False
        self.need_discard = False
        self.labels = []       # (num, index_in_lines)
        self.symdecls = set()
        self._setup_operands()

    # ------------------------------------------------------------ operands
    def _setup_operands(self):
        a = self.asm
        for o in a.outputs:
            c = o.constraint
            inout = '+' in c
            kind = self._kind(c)
            self.ops.append({'kind': kind, 'expr': o.expr, 'in': inout, 'out': True,
                             'name': o.name, 'tied': None})
        for o in a.inputs:
            c = o.constraint
            if c.isdigit():
                tied = int(c)
                self.ops[tied]['in'] = True
                self.ops[tied]['in_expr'] = o.expr
                self.ops.append({'kind': 'tied', 'expr': o.expr, 'in': True, 'out': False,
                                 'name': o.name, 'tied': tied})
                continue
            self.ops.append({'kind': self._kind(c), 'expr': o.expr, 'in': True, 'out': False,
                             'name': o.name, 'tied': None})

    @staticmethod
    def _kind(c):
        c = c.replace('=', '').replace('+', '').replace('&', '')
        if c in ('r', 'd'):
            return 'gpr'
        if c == 'f':
            return 'fpr'
        if c == 'm':
            return 'mem'
        if c in ('i', 'n'):
            return 'imm'
        raise AsmTranslateError('constraint ' + c)

    def _op_index(self, tok):
        m = _OPN_RE.match(tok)
        if not m:
            return None
        if m.group(1) is not None:
            idx = int(m.group(1))
        else:
            names = [o['name'] for o in self.ops]
            idx = names.index(m.group(2))
        if self.ops[idx]['kind'] == 'tied':
            idx = self.ops[idx]['tied']
        return idx

    # ------------------------------------------------------------ registers
    def gpr(self, tok, write=False):
        """C lvalue (pc_gpr) for a GPR operand token."""
        idx = self._op_index(tok)
        if idx is not None:
            if self.ops[idx]['kind'] != 'gpr':
                raise AsmTranslateError(f'{tok} is not a GPR operand')
            return f'_o{idx}'
        m = _GPR_RE.match(tok)
        if m:
            n = int(m.group(1))
        elif tok.startswith('$') and tok[1:] in GPR_ABI:
            n = GPR_ABI[tok[1:]]
        else:
            raise AsmTranslateError('gpr ' + tok)
        if n == 0:
            if write:
                self.need_discard = True
                return '_rdiscard'
            self.need_zero = True
            return '_rzero'
        self.gprs.add(n)
        return f'_r{n}'

    def fpr(self, tok):
        idx = self._op_index(tok)
        if idx is not None:
            if self.ops[idx]['kind'] != 'fpr':
                raise AsmTranslateError(f'{tok} is not an FPR operand')
            return f'_o{idx}'
        m = _FPR_RE.match(tok)
        if not m:
            raise AsmTranslateError('fpr ' + tok)
        n = int(m.group(1))
        self.fprs.add(n)
        return f'_f{n}'

    @staticmethod
    def vf(tok):
        """(C float* expression, field-suffix) for a vf register."""
        m = _VF_RE.match(tok)
        if not m:
            raise AsmTranslateError('vf ' + tok)
        return f'pc_vu0.vf[{int(m.group(1))}]', m.group(2)

    def vsrc_t(self, tok):
        """t operand of a VU op: (pointer expr, broadcast lane or -1)."""
        if tok in ('Q', '$Q'):
            return '(&pc_vu0.q)', 0
        if tok in ('I', '$I'):
            return '(&pc_vu0.i)', 0
        p, suf = self.vf(tok)
        if len(suf) == 1:
            return p, LANE[suf]
        return p, -1

    def vlane(self, tok):
        """A single float lane `vfNx`."""
        p, suf = self.vf(tok)
        if len(suf) != 1:
            raise AsmTranslateError('lane ' + tok)
        return f'{p}[{LANE[suf]}]'

    @staticmethod
    def vi(tok):
        m = _VI_RE.match(tok)
        if not m:
            raise AsmTranslateError('vi ' + tok)
        return int(m.group(1))

    def imm(self, tok):
        tok = tok.strip()
        idx = self._op_index(tok)
        if idx is not None:
            o = self.ops[idx]
            if o['kind'] != 'imm':
                raise AsmTranslateError('imm operand ' + tok)
            return f'((pc_s64)({o["expr"]}))'
        m = re.match(r'^%(hi|lo)\((.+)\)$', tok)
        if m:
            raise AsmTranslateError('bare hi/lo')
        try:
            return str(int(tok, 0))
        except ValueError:
            raise AsmTranslateError('immediate ' + tok)

    def symaddr(self, inner):
        idx = self._op_index(inner)
        if idx is not None:
            return f'((pc_uptr)({self.ops[idx]["expr"]}))'
        # a symbol named only in the asm text: bind a private C name to it
        cname = f'_pc_sym_{inner}'
        self.symdecls.add(f'extern char {cname}[] __asm__("{inner}");')
        return f'((pc_uptr){cname})'

    def addr(self, tok):
        """Address expression of a memory operand."""
        tok = tok.strip()
        idx = self._op_index(tok)
        if idx is not None:
            o = self.ops[idx]
            if o['kind'] != 'mem':
                raise AsmTranslateError('mem operand ' + tok)
            return f'_o{idx}'
        m = _MEM_RE.match(tok)
        if not m:
            raise AsmTranslateError('mem ' + tok)
        off, base = m.group(1).strip(), m.group(2).strip()
        b = self.gpr(base)
        if not off:
            o = '0'
        elif off.startswith('%lo('):
            o = '0'
        else:
            o = self.imm(off)
        return f'((pc_uptr)({b}.w[0] + ({o})))'

    # ------------------------------------------------------------ translate
    def translate(self):
        lines = []
        for raw in re.split(r'[\n;]', self.asm.template.replace('%%', '%')):
            s = raw.split('#')[0].strip()
            while True:
                m = _LABEL_RE.match(s)
                if m and not s.startswith('.'):
                    lines.append(('label', m.group(1)))
                    s = m.group(2).strip()
                    continue
                break
            if s:
                lines.append(('insn', s))
        # label numbering
        label_pos = [(v, i) for i, (k, v) in enumerate(lines) if k == 'label']
        self._label_pos = label_pos
        body = []
        noreorder = False
        i = 0
        while i < len(lines):
            kind, s = lines[i]
            if kind == 'label':
                body.append(f'{self._cl(i)}: ;')
                i += 1
                continue
            mn, _, rest = s.partition(' ')
            mn = mn.strip()
            args = _split_args(rest.strip()) if rest.strip() else []
            if mn == '.set':
                if args and args[0] == 'noreorder':
                    noreorder = True
                elif args and args[0] == 'reorder':
                    noreorder = False
                i += 1
                continue
            if mn.startswith('.'):
                raise AsmTranslateError('directive ' + s)
            if self._is_branch(mn):
                cond, target = self._branch(mn, args, i)
                delay = ''
                if noreorder and i + 1 < len(lines) and lines[i + 1][0] == 'insn':
                    dmn, _, drest = lines[i + 1][1].partition(' ')
                    dargs = _split_args(drest.strip()) if drest.strip() else []
                    delay = self._insn(dmn.strip(), dargs)
                    i += 1
                if cond is None:
                    body.append(f'{delay} goto {target};')
                else:
                    body.append(f'{{ int _c = ({cond}); {delay} if (_c) goto {target}; }}')
                i += 1
                continue
            body.append(self._insn(mn, args))
            i += 1
        return self._wrap(body)

    def _cl(self, i):
        return f'_pcL{self.uid}_{i}'

    def _resolve_label(self, ref, at):
        m = re.match(r'^(\w+?)([bf])$', ref)
        if m:
            name, d = m.group(1), m.group(2)
            if d == 'b':
                cands = [p for (v, p) in self._label_pos if v == name and p < at]
                if cands:
                    return self._cl(cands[-1])
            else:
                cands = [p for (v, p) in self._label_pos if v == name and p > at]
                if cands:
                    return self._cl(cands[0])
        cands = [p for (v, p) in self._label_pos if v == ref]
        if cands:
            return self._cl(cands[0])
        raise AsmTranslateError('label ' + ref)

    @staticmethod
    def _is_branch(mn):
        return mn in ('b', 'j', 'beq', 'bne', 'beqz', 'bnez', 'bc1t', 'bc1f', 'bltz', 'bgez',
                      'blez', 'bgtz')

    def _branch(self, mn, args, at):
        tgt = self._resolve_label(args[-1], at)
        if mn in ('b', 'j'):
            return None, tgt
        if mn in ('beq', 'bne'):
            a, b = self.gpr(args[0]), self.gpr(args[1])
            op = '==' if mn == 'beq' else '!='
            return f'{a}.d[0] {op} {b}.d[0]', tgt
        if mn in ('beqz', 'bnez'):
            a = self.gpr(args[0])
            return f'{a}.d[0] {"==" if mn == "beqz" else "!="} 0', tgt
        if mn in ('bltz', 'bgez', 'blez', 'bgtz'):
            a = self.gpr(args[0])
            op = {'bltz': '<', 'bgez': '>=', 'blez': '<=', 'bgtz': '>'}[mn]
            return f'{a}.sd[0] {op} 0', tgt
        self.need_fcc = True
        return ('_fcc' if mn == 'bc1t' else '!_fcc'), tgt

    def _insn(self, mn, a):
        base, _, field = mn.partition('.')
        # interlock suffixes
        if mn in ('qmtc2.i', 'qmtc2.ni', 'qmfc2.i', 'qmfc2.ni', 'ctc2.i', 'ctc2.ni',
                  'cfc2.i', 'cfc2.ni'):
            mn = base
            field = ''
        g = self.gpr
        # ---------------- no-ops
        if mn in ('nop', 'vnop', 'vwaitq', 'sync', 'sync.l', 'sync.p', 'ei', 'di', 'ssnop'):
            return ';'
        if mn == 'break':
            return f'pc_ps2_break("asm{self.uid}");'
        # ---------------- VU0 transfers
        if mn == 'lqc2':
            p, _ = self.vf(a[0])
            return f'pc_copy16({p}, (const void *)pc_qaddr({self.addr(a[1])}));'
        if mn == 'sqc2':
            p, _ = self.vf(a[0])
            return f'pc_copy16((void *)pc_qaddr({self.addr(a[1])}), {p});'
        if mn == 'qmtc2':
            p, _ = self.vf(a[1])
            return f'{{ pc_copy16({p}, &{g(a[0])}); pc_vu0.vf[0][0] = pc_vu0.vf[0][1] = pc_vu0.vf[0][2] = 0.0f; pc_vu0.vf[0][3] = 1.0f; }}'
        if mn == 'qmfc2':
            p, _ = self.vf(a[1])
            return f'pc_copy16(&{g(a[0], True)}, {p});'
        if mn == 'ctc2':
            return f'pcv_ctc2({self.vi(a[1])}, {g(a[0])}.w[0]);'
        if mn == 'cfc2':
            d = g(a[0], True)
            return f'{d}.sd[0] = pc_sext32(pcv_cfc2({self.vi(a[1])}));'
        if mn == 'vcallms':
            return f'pc_vu0_callms({self.imm(a[0])});'
        if mn == 'vcallmsr':
            return 'pc_vu0_callms(pc_vu0.cmsar0 * 8);'  # CMSAR0 holds the address / 8
        # ---------------- VU0 arithmetic
        if base.startswith('v') and base not in ('vcallms',):
            return self._vu(base, field, a)
        # ---------------- GPR loads/stores
        if mn == 'lq':
            return f'pc_copy16(&{g(a[0], True)}, (const void *)pc_qaddr({self.addr(a[1])}));'
        if mn == 'sq':
            return f'pc_copy16((void *)pc_qaddr({self.addr(a[1])}), &{g(a[0])});'
        if mn == 'ld':
            return f'{g(a[0], True)}.d[0] = pc_ld64({self.addr(a[1])});'
        if mn == 'sd':
            return f'pc_st64({self.addr(a[1])}, {g(a[0])}.d[0]);'
        if mn == 'lw':
            return f'{g(a[0], True)}.sd[0] = pc_sext32(pc_ld32({self.addr(a[1])}));'
        if mn == 'lwu':
            return f'{g(a[0], True)}.d[0] = pc_ld32({self.addr(a[1])});'
        if mn == 'sw':
            return f'pc_st32({self.addr(a[1])}, {g(a[0])}.w[0]);'
        if mn == 'lh':
            return f'{g(a[0], True)}.sd[0] = (pc_s16)pc_ld16({self.addr(a[1])});'
        if mn == 'lhu':
            return f'{g(a[0], True)}.d[0] = pc_ld16({self.addr(a[1])});'
        if mn == 'sh':
            return f'pc_st16({self.addr(a[1])}, (pc_u16){g(a[0])}.w[0]);'
        # unaligned pairs: each half performs the whole unaligned access
        if mn == 'ldl':
            return f'{g(a[0], True)}.d[0] = pc_ld64({self.addr(a[1])} - 7);'
        if mn == 'ldr':
            return f'{g(a[0], True)}.d[0] = pc_ld64({self.addr(a[1])});'
        if mn == 'lwl':
            return f'{g(a[0], True)}.sd[0] = pc_sext32(pc_ld32({self.addr(a[1])} - 3));'
        if mn == 'lwr':
            return f'{g(a[0], True)}.sd[0] = pc_sext32(pc_ld32({self.addr(a[1])}));'
        if mn == 'sdl':
            return ';'
        if mn == 'sdr':
            return f'pc_st64({self.addr(a[1])}, {g(a[0])}.d[0]);'
        if mn == 'lwc1':
            return f'{self.fpr(a[0])}.u = pc_ld32({self.addr(a[1])});'
        if mn == 'swc1':
            return f'pc_st32({self.addr(a[1])}, {self.fpr(a[0])}.u);'
        # ---------------- GPR ALU
        if mn == 'move':
            return f'{g(a[0], True)} = {g(a[1])};'
        if mn in ('addi', 'addiu'):
            if a[2].startswith('%lo('):
                return f'{g(a[0], True)} = {g(a[1])};'
            return f'{g(a[0], True)}.sd[0] = pc_sext32({g(a[1])}.w[0] + (pc_u32)({self.imm(a[2])}));'
        if mn in ('daddi', 'daddiu'):
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] + (pc_u64)({self.imm(a[2])});'
        if mn in ('add', 'addu'):
            return f'{g(a[0], True)}.sd[0] = pc_sext32({g(a[1])}.w[0] + {g(a[2])}.w[0]);'
        if mn in ('sub', 'subu'):
            return f'{g(a[0], True)}.sd[0] = pc_sext32({g(a[1])}.w[0] - {g(a[2])}.w[0]);'
        if mn in ('daddu', 'dadd'):
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] + {g(a[2])}.d[0];'
        if mn in ('dsubu', 'dsub'):
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] - {g(a[2])}.d[0];'
        if mn == 'andi':
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] & (pc_u64)({self.imm(a[2])} & 0xffff);'
        if mn == 'ori':
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] | (pc_u64)({self.imm(a[2])} & 0xffff);'
        if mn in ('and', 'or', 'xor'):
            op = {'and': '&', 'or': '|', 'xor': '^'}[mn]
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] {op} {g(a[2])}.d[0];'
        if mn == 'slti':
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.sd[0] < (pc_s64)({self.imm(a[2])});'
        if mn == 'slt':
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.sd[0] < {g(a[2])}.sd[0];'
        if mn == 'sltu':
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] < {g(a[2])}.d[0];'
        if mn == 'dsrl':
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] >> {self.imm(a[2])};'
        if mn == 'dsll':
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] << {self.imm(a[2])};'
        if mn == 'dsra':
            return f'{g(a[0], True)}.sd[0] = {g(a[1])}.sd[0] >> {self.imm(a[2])};'
        if mn == 'dsrl32':
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] >> (32 + {self.imm(a[2])});'
        if mn == 'dsll32':
            return f'{g(a[0], True)}.d[0] = {g(a[1])}.d[0] << (32 + {self.imm(a[2])});'
        if mn == 'sll':
            return f'{g(a[0], True)}.sd[0] = pc_sext32({g(a[1])}.w[0] << {self.imm(a[2])});'
        if mn == 'srl':
            return f'{g(a[0], True)}.sd[0] = pc_sext32({g(a[1])}.w[0] >> {self.imm(a[2])});'
        if mn == 'sra':
            return f'{g(a[0], True)}.sd[0] = pc_sext32((pc_u32)({g(a[1])}.sw[0] >> {self.imm(a[2])}));'
        if mn == 'movn':
            return f'if ({g(a[2])}.d[0] != 0) {g(a[0], True)}.d[0] = {g(a[1])}.d[0];'
        if mn == 'movz':
            return f'if ({g(a[2])}.d[0] == 0) {g(a[0], True)}.d[0] = {g(a[1])}.d[0];'
        if mn == 'lui':
            m = re.match(r'^%hi\((.+)\)$', a[1])
            if m:
                return f'{g(a[0], True)}.sd[0] = pc_sext32((pc_u32){self.symaddr(m.group(1))});'
            return f'{g(a[0], True)}.sd[0] = pc_sext32((pc_u32)({self.imm(a[1])}) << 16);'
        if mn == 'li':
            return f'{g(a[0], True)}.sd[0] = (pc_s64)({self.imm(a[1])});'
        if mn == 'la':
            return f'{g(a[0], True)}.sd[0] = pc_sext32((pc_u32){self.symaddr(a[1])});'
        # ---------------- MMI
        mmi = {'pextlw', 'pextuw', 'pextlh', 'pcpyld', 'pcpyud', 'pcgth', 'pcgtw', 'pmaxw',
               'pminw', 'ppach', 'ppacb', 'ppacw'}
        if mn in mmi:
            return f'pc_{mn}(&{g(a[0], True)}, {g(a[1])}, {g(a[2])});'
        if mn == 'pexew':
            return f'pc_pexew(&{g(a[0], True)}, {g(a[1])});'
        if mn in ('pxor', 'por', 'pand', 'pnor'):
            d, s, t = g(a[0], True), g(a[1]), g(a[2])
            if mn == 'pnor':
                return f'{{ pc_gpr _t; _t.d[0] = ~({s}.d[0] | {t}.d[0]); _t.d[1] = ~({s}.d[1] | {t}.d[1]); {d} = _t; }}'
            op = {'pxor': '^', 'por': '|', 'pand': '&'}[mn]
            return f'{{ pc_gpr _t; _t.d[0] = {s}.d[0] {op} {t}.d[0]; _t.d[1] = {s}.d[1] {op} {t}.d[1]; {d} = _t; }}'
        if mn == 'pcpyh':
            d, t = g(a[0], True), g(a[1])
            return (f'{{ pc_gpr _t; int _k; for (_k = 0; _k < 4; _k++) {{ _t.h[_k] = {t}.h[0]; '
                    f'_t.h[4 + _k] = {t}.h[4]; }} {d} = _t; }}')
        # ---------------- FPU
        if mn == 'mtc1':
            return f'{self.fpr(a[1])}.u = {g(a[0])}.w[0];'
        if mn == 'mfc1':
            return f'{g(a[0], True)}.sd[0] = pc_sext32({self.fpr(a[1])}.u);'
        if mn == 'li.s':
            return f'{self.fpr(a[0])}.f = {a[1]}f;'
        if mn == 'mov.s':
            return f'{self.fpr(a[0])}.f = {self.fpr(a[1])}.f;'
        if mn in ('add.s', 'sub.s', 'mul.s', 'div.s'):
            op = {'add.s': '+', 'sub.s': '-', 'mul.s': '*', 'div.s': '/'}[mn]
            return f'{self.fpr(a[0])}.f = {self.fpr(a[1])}.f {op} {self.fpr(a[2])}.f;'
        if mn in ('neg.s', 'abs.s', 'sqrt.s'):
            fn = {'neg.s': '-', 'abs.s': '__builtin_fabsf', 'sqrt.s': '__builtin_sqrtf'}[mn]
            return f'{self.fpr(a[0])}.f = {fn}({self.fpr(a[1])}.f);'
        if mn in ('c.lt.s', 'c.le.s', 'c.eq.s'):
            self.need_fcc = True
            op = {'c.lt.s': '<', 'c.le.s': '<=', 'c.eq.s': '=='}[mn]
            return f'_fcc = {self.fpr(a[0])}.f {op} {self.fpr(a[1])}.f;'
        if mn == 'cvt.w.s':
            return f'{self.fpr(a[0])}.s = pc_ftoi_sat({self.fpr(a[1])}.f);'
        if mn == 'cvt.s.w':
            return f'{self.fpr(a[0])}.f = (float){self.fpr(a[1])}.s;'
        raise AsmTranslateError('instruction ' + mn + ' ' + ','.join(a))

    def _vu(self, base, field, a):
        m = _mask(field) if field else 15
        # operations with ACC destination use names ending in 'a' + optional bc
        mbc = re.match(r'^v(add|sub|mul|madd|msub|max|mini)(a?)([xyzwqi]?)$', base)
        if mbc:
            op, acc, bc = mbc.groups()
            if acc:
                srcs = a[1:]
            else:
                srcs = a[1:]
            s, _ = self.vf(srcs[0])
            if bc in ('q', 'i'):
                t, lane = ('(&pc_vu0.q)', 0) if bc == 'q' else ('(&pc_vu0.i)', 0)
            elif bc:
                t, _ = self.vf(srcs[1].rstrip('xyzw') if len(srcs) > 1 else srcs[1])
                tv, suf = self.vf(srcs[1])
                t, lane = tv, LANE[bc]
            else:
                t, lane = self.vsrc_t(srcs[1])
            if acc:
                if op in ('max', 'mini'):
                    raise AsmTranslateError('acc ' + base)
                return f'pcv_{op}a({s}, {t}, {lane}, {m});'
            d, _ = self.vf(a[0])
            return f'pcv_{op}({d}, {s}, {t}, {lane}, {m});'
        if base == 'vopmula':
            s, _ = self.vf(a[1])
            t, _ = self.vf(a[2])
            return f'pcv_opmula({s}, {t});'
        if base == 'vopmsub':
            d, _ = self.vf(a[0])
            s, _ = self.vf(a[1])
            t, _ = self.vf(a[2])
            return f'pcv_opmsub({d}, {s}, {t});'
        if base in ('vmove', 'vmr32', 'vabs'):
            d, _ = self.vf(a[0])
            s, _ = self.vf(a[1])
            return f'pcv_{base[1:]}({d}, {s}, {m});'
        mi = re.match(r'^v(itof|ftoi)(0|4|12|15)$', base)
        if mi:
            d, _ = self.vf(a[0])
            s, _ = self.vf(a[1])
            return f'pcv_{mi.group(1)}({d}, {s}, {mi.group(2)}, {m});'
        if base == 'vdiv':
            return f'pcv_div({self.vlane(a[1])}, {self.vlane(a[2])});'
        if base == 'vsqrt':
            return f'pcv_sqrt({self.vlane(a[1])});'
        if base == 'vrsqrt':
            return f'pcv_rsqrt({self.vlane(a[1])}, {self.vlane(a[2])});'
        if base == 'vclipw':
            s, _ = self.vf(a[0])
            return f'pcv_clipw({s}, {self.vlane(a[1])});'
        if base == 'vrinit':
            return f'pcv_rinit({self.vlane(a[1])});'
        if base == 'vrnext':
            d, _ = self.vf(a[0])
            return f'pcv_rnext({d}, {m});'
        if base == 'vmfir':
            d, _ = self.vf(a[0])
            return f'pcv_mfir({d}, pc_vu0.vi[{self.vi(a[1])}], {m});'
        if base == 'viaddi':
            d, s = self.vi(a[0]), self.vi(a[1])
            if d == 0:
                return ';'
            return f'pc_vu0.vi[{d}] = (pc_vu0.vi[{s}] + ({self.imm(a[2])})) & 0xffff;'
        if base == 'vnop':
            return ';'
        raise AsmTranslateError('vu ' + base + '.' + field)

    def _wrap(self, body):
        decl = []
        pre = []
        post = []
        for idx, o in enumerate(self.ops):
            k = o['kind']
            if k == 'tied':
                continue
            if k == 'gpr':
                decl.append(f'pc_gpr _o{idx};')
                if o['in']:
                    src = o.get('in_expr') or o['expr']
                    pre.append(f'{{ __auto_type _pc_v = ({src}); __builtin_memset(&_o{idx}, 0, 16); __builtin_memcpy(&_o{idx}, &_pc_v, sizeof(_pc_v) > 16 ? 16 : sizeof(_pc_v)); if (sizeof(_pc_v) == 4) _o{idx}.sd[0] = (pc_s64)_o{idx}.sw[0]; }}')
                else:
                    pre.append(f'__builtin_memset(&_o{idx}, 0, 16);')
                if o['out']:
                    post.append(f'__builtin_memcpy(&({o["expr"]}), &_o{idx}, sizeof({o["expr"]}) > 16 ? 16 : sizeof({o["expr"]}));')
            elif k == 'fpr':
                decl.append(f'pc_fpr _o{idx};')
                if o['in']:
                    src = o.get('in_expr') or o['expr']
                    pre.append(f'_o{idx}.f = ({src});')
                else:
                    pre.append(f'_o{idx}.u = 0;')
                if o['out']:
                    post.append(f'({o["expr"]}) = _o{idx}.f;')
            elif k == 'mem':
                decl.append(f'pc_uptr _o{idx} = (pc_uptr)&({o["expr"]});')
        for n in sorted(self.gprs):
            decl.append(f'pc_gpr _r{n} = {{{{0, 0}}}};')
        for n in sorted(self.fprs):
            decl.append(f'pc_fpr _f{n}; _f{n}.u = 0;')
        if self.need_zero:
            decl.append('const pc_gpr _rzero = {{0, 0}};')
        if self.need_discard:
            decl.append('pc_gpr _rdiscard;')
        if self.need_fcc:
            decl.append('int _fcc = 0;')
        parts = sorted(self.symdecls) + decl + pre + body + post
        if self.need_discard:
            parts.append('(void)_rdiscard;')
        if self.need_fcc:
            parts.append('(void)_fcc;')
        return 'do { ' + ' '.join(parts) + ' } while (0)'


def translate(asm, uid):
    return Translator(asm, uid).translate()
