#!/usr/bin/env python3
"""PC-port rewriter for one preprocessed game TU.

    pcfix.py IN.i OUT.i [--report REPORT.json]

Runs between `gcc -E` and the real compile in the PC build
(pc/configure.py).  It changes only tokens that came from game sources
(src/, include/), never from pc/ or system headers, and leaves the PS2
matching build untouched.  The rewrites are the EE-vs-i386 dialect gaps
that cannot be expressed with a define:

  1. EE `long` is 64-bit: a lone `long` becomes `long long`.
  2. `__attribute__((mode(TI)))` (128-bit integer, not available on i386)
     becomes a 16-byte GCC vector (`vector_size(16)`), keeping size and
     16-byte alignment.
  3. File-scope `extern T x;` that the same TU later defines `static`
     (GCC 2.96 accepted it, modern GCC refuses) becomes `static T x;`.
  4. Every R5900/VU0 inline-asm statement is replaced by C operating on the
     emulated EE state (pc/tools/asm2c.py, pc/include/pc_ps2.h).
     Statements it cannot translate become a call to
     pc_ps2_untranslated() and are listed in the report.
  5. A prototype that orders float and integer parameters differently from
     the function's definition (fine on the EE, which passes floats in $f12..
     and integers in $a0.. independently) is reordered to the definition's
     order, and so is every call to it in the TU: the k-th float argument
     goes to the k-th float parameter, the k-th integer one to the k-th
     integer parameter, extra arguments last (--sigdb, from sigscan.py).
  6. Register file-scope char arrays and hoist proven pointer-context game
     strings into writable buffers for language packs (pc/tools/lstr.py).
"""
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(__file__))
from ctok import tokenize, untokenize, match_paren, Tok   # noqa: E402
from asmparse import find_asm                             # noqa: E402
from asm2c import translate, AsmTranslateError            # noqa: E402
from lstr import rewrite as rewrite_language_strings      # noqa: E402

_MARKER_RE = re.compile(r'^#\s*(\d+)\s+"([^"]*)"')

SKIP_IDS = {'__attribute__', '__attribute', '__asm__', '__asm', 'asm', 'sizeof',
            '__typeof__', 'typeof', '__typeof', '__extension__', 'const', 'volatile',
            'int', 'char', 'short', 'long', 'float', 'double', 'void', 'unsigned',
            'signed', 'struct', 'union', 'enum', 'static', 'extern', 'register',
            'inline', '__inline__', '__inline', '__restrict', 'restrict', '_Bool'}


def is_game_file(path):
    p = path.lstrip('./')
    return p.startswith('src/') or p.startswith('include/')


def annotate_origin(toks):
    """Return (is_game, file, line) per token from cpp line markers."""
    origin = []
    cur_file, cur_line, game = '', 0, False
    for t in toks:
        if t.kind == 'marker':
            m = _MARKER_RE.match(t.text)
            if m:
                cur_file = m.group(2)
                cur_line = int(m.group(1)) - 1
                game = is_game_file(cur_file)
            origin.append((False, cur_file, cur_line))
            continue
        cur_line += t.pre.count('\n')
        origin.append((game, cur_file, cur_line))
    return origin


def rewrite_long_and_ti(toks, origin):
    n = len(toks)

    def prev_tok(i):
        j = i - 1
        while j >= 0 and toks[j].kind == 'marker':
            j -= 1
        return toks[j] if j >= 0 else None

    def next_tok(i):
        j = i + 1
        while j < n and toks[j].kind == 'marker':
            j += 1
        return toks[j] if j < n else None

    i = 0
    while i < n:
        t = toks[i]
        if origin[i][0] and t.kind == 'id':
            if t.text == 'long':
                p, q = prev_tok(i), next_tok(i)
                if not (p and p.text == 'long') and not (q and q.text in ('long', 'double')):
                    t.text = 'long long'
            elif t.text in ('mode', '__mode__') and i + 3 < n and toks[i + 1].text == '(' \
                    and toks[i + 2].text in ('TI', '__TI__') and toks[i + 3].text == ')':
                t.text = 'vector_size'
                toks[i + 2].text = '16'
        i += 1


def _statements(toks):
    """Yield (start, end) token ranges of file-scope declarations/definitions."""
    n = len(toks)
    i = 0
    start = None
    while i < n:
        t = toks[i]
        if t.kind == 'marker':
            i += 1
            continue
        if start is None:
            start = i
        if t.text == '(' or t.text == '[':
            i = match_paren(toks, i, t.text, ')' if t.text == '(' else ']') + 1
            continue
        if t.text == '{':
            j = match_paren(toks, i, '{', '}')
            k = i - 1
            while k >= 0 and toks[k].kind == 'marker':
                k -= 1
            # function definition: `) {` (or an attribute list before the brace)
            if toks[k].text == ')' and not any(toks[x].text == '=' for x in range(start, i)):
                yield start, j, True
                start = None
                i = j + 1
                continue
            i = j + 1
            continue
        if t.text == ';':
            yield start, i, False
            start = None
        i += 1


def _declared_names(toks, s, e):
    names = []
    depth_skip = False
    i = s
    while i <= e:
        t = toks[i]
        if t.text in ('(', '['):
            close = ')' if t.text == '(' else ']'
            j = match_paren(toks, i, t.text, close)
            # `(*name)` declarators
            inner = [x for x in toks[i + 1:j] if x.kind != 'marker']
            if t.text == '(' and len(inner) >= 2 and inner[0].text == '*':
                for x in inner[1:]:
                    if x.kind == 'id' and x.text not in SKIP_IDS:
                        names.append(x.text)
                        break
                    if x.text not in ('*',):
                        break
            i = j + 1
            continue
        if t.text == '{':
            i = match_paren(toks, i, '{', '}') + 1
            continue
        if t.text == '=':
            # skip the initializer to the next top-level comma
            j = i + 1
            while j <= e and toks[j].text not in (',', ';'):
                if toks[j].text in ('(', '[', '{'):
                    c = {'(': ')', '[': ']', '{': '}'}[toks[j].text]
                    j = match_paren(toks, j, toks[j].text, c)
                j += 1
            i = j
            continue
        if t.kind == 'id' and t.text not in SKIP_IDS:
            j = i + 1
            while j <= e and toks[j].kind == 'marker':
                j += 1
            if j <= e and toks[j].text in ('[', '=', ';', ',', '(', '__attribute__', '{',
                                           '__asm__', 'asm', ':'):
                names.append(t.text)
        i += 1
    return names


def fix_extern_static(toks, origin):
    stmts = []
    for s, e, is_fn in _statements(toks):
        head = [k for k in range(s, min(e + 1, s + 8)) if toks[k].kind == 'id']
        if not head:
            continue
        storage = None
        for k in head:
            if toks[k].text in ('static', 'extern', 'typedef'):
                storage = (toks[k].text, k)
                break
            if toks[k].text not in ('__extension__', 'const', 'volatile', '__inline__', 'inline'):
                break
        stmts.append((s, e, is_fn, storage))
    statics = {}
    for s, e, is_fn, storage in stmts:
        if storage and storage[0] == 'static':
            for name in _declared_names(toks, s, e):
                statics.setdefault(name, s)
    changed = []
    for s, e, is_fn, storage in stmts:
        if not storage or storage[0] != 'extern':
            continue
        k = storage[1]
        if not origin[k][0]:
            continue
        names = _declared_names(toks, s, e)
        if names and all(nm in statics for nm in names) and any(statics[nm] > s for nm in names):
            toks[k].text = 'static'
            changed.extend(names)
    return changed


def _stmt_end(toks, i):
    """Index of the `;` ending the declaration that starts at i (same depth)."""
    n = len(toks)
    while i < n:
        t = toks[i].text
        if t in ('(', '[', '{'):
            i = match_paren(toks, i, t, {'(': ')', '[': ']', '{': '}'}[t])
        elif t in (';', '}'):
            return i
        i += 1
    return n - 1


def fix_const_mismatch(toks, origin):
    """GCC 2.96 accepted `extern char x[];` next to `const char x[16]`; unify by
    dropping the object-level `const` from every declaration of such a name."""
    decls = {}
    stmts = [(s, e) for s, e, is_fn in _statements(toks) if not is_fn]
    for k, t in enumerate(toks):
        if t.text == 'extern' and origin[k][0]:
            stmts.append((k, _stmt_end(toks, k)))
    seen = set()
    for s, e in stmts:
        if (s, e) in seen:
            continue
        seen.add((s, e))
        ids = [toks[k].text for k in range(s, min(e, s + 6)) if toks[k].kind == 'id']
        if 'typedef' in ids:
            continue
        names = _declared_names(toks, s, e)
        if len(names) != 1:
            continue
        name = names[0]
        consts = []
        pointer = False
        for k in range(s, e + 1):
            if toks[k].text == '=' or toks[k].text == name:
                break
            if toks[k].text == 'const':
                consts.append(k)
            if toks[k].text in ('*', '('):
                pointer = True
        if pointer:
            continue
        decls.setdefault(name, []).append(consts)
    changed = []
    for name, lst in decls.items():
        if any(c for c in lst) and any(not c for c in lst):
            for c in lst:
                for k in c:
                    if origin[k][0]:
                        toks[k].text = ''
            changed.append(name)
    return changed


def _lhs_range(toks, eq):
    """Token range of the lvalue left of the `=` at index eq (postfix/unary chain)."""
    k = eq - 1
    end = k
    while k >= 0:
        t = toks[k]
        if t.kind == 'marker':
            k -= 1
            continue
        if t.text in (']', ')'):
            open_ = '[' if t.text == ']' else '('
            d = 0
            j = k
            while j >= 0:
                if toks[j].text == t.text:
                    d += 1
                elif toks[j].text == open_:
                    d -= 1
                    if d == 0:
                        break
                j -= 1
            if open_ == '(' and j > 0 and toks[j - 1].text in ('if', 'while', 'for', 'switch'):
                break
            k = j - 1
            continue
        if t.kind == 'id' and t.text not in ('else', 'return', 'do', 'case', 'goto'):
            k -= 1
            continue
        if t.text in ('.', '->', '*', '&'):
            k -= 1
            continue
        break
    if k + 1 > end:
        return None
    return k + 1, end


def fix_quadword(toks, origin):
    """`q = 0` and `(Quadword)0x...` for the 128-bit types that became vectors."""
    n = len(toks)
    qtypes = set()
    i = 0
    while i < n:
        if toks[i].text == 'typedef':
            e = _stmt_end(toks, i)
            txt = [toks[k].text for k in range(i, e)]
            if 'vector_size' in txt and '16' in txt:
                k = txt.index('vector_size')
                # the declared name: last identifier before __attribute__
                for j in range(i + k, i, -1):
                    if toks[j].kind == 'id' and toks[j].text not in SKIP_IDS \
                            and toks[j].text not in ('vector_size', '__attribute__'):
                        qtypes.add(toks[j].text)
                        break
            i = e
        i += 1
    if not qtypes:
        return 0
    qvars = set()
    for i in range(n - 1):
        if toks[i].text in qtypes and toks[i + 1].kind == 'id' and toks[i + 1].text not in SKIP_IDS:
            if i + 2 < n and toks[i + 2].text == '(':
                continue
            qvars.add(toks[i + 1].text)
    count = 0
    # `QT name[..] = { NUMBER, ... }` / `QT name = NUMBER`: on the EE a 128-bit
    # integer constant; a vector element initialized from it keeps only the
    # low 32 bits (the battle-effect colour tables, coltbl_* in ov01).
    for i in range(n - 2):
        if toks[i].text not in qtypes or toks[i + 1].kind != 'id' or not origin[i + 1][0]:
            continue
        k = i + 2
        while k < n and toks[k].text not in ('=', ';', ',', '(', ')'):
            k += 1
        if k >= n - 1 or toks[k].text != '=':
            continue
        if toks[k + 1].kind == 'num':
            span = [k + 1]
        elif toks[k + 1].text == '{':
            span, depth, j = [], 0, k + 1
            while j < n:
                if toks[j].text == '{':
                    depth += 1
                elif toks[j].text == '}':
                    depth -= 1
                    if depth == 0:
                        break
                elif depth == 1 and toks[j].kind == 'num' and toks[j - 1].text in ('{', ',') \
                        and toks[j + 1].text in ('}', ','):
                    span.append(j)
                j += 1
        else:
            continue
        for j in span:
            v = int(toks[j].text.rstrip('uUlL'), 0)
            words = [(v >> (32 * w)) & 0xffffffff for w in range(4)]
            toks[j].text = '{' + ', '.join(hex(w) + 'u' for w in words) + '}'
            count += 1
    for i in range(1, n - 1):
        t = toks[i]
        if not origin[i][0]:
            continue
        # (QT) NUMBER
        if t.kind == 'num' and toks[i - 1].text == ')' and i >= 3 and toks[i - 2].text in qtypes \
                and toks[i - 3].text == '(':
            v = int(t.text.rstrip('uUlL'), 0)
            words = [(v >> (32 * k)) & 0xffffffff for k in range(4)]
            t.text = '((pc_v4u){' + ', '.join(hex(w) + 'u' for w in words) + '})'
            toks[i - 3].text = toks[i - 2].text = toks[i - 1].text = ''
            count += 1
            continue
        if t.text == '0' and toks[i - 1].text == '=' and toks[i + 1].text in (';', ','):
            lhs = _lhs_range(toks, i - 1)
            if lhs is None:
                continue
            ls, le = lhs
            ltxt = [toks[k].text for k in range(ls, le + 1)]
            if ltxt and ltxt[0] == '.' and toks[ls - 1].text in ('{', ','):
                continue        # designated initializer
            # declaration `QT name = 0`
            if ls >= 1 and toks[ls - 1].text in qtypes and len(ltxt) == 1:
                t.text = '{0}'
                count += 1
                continue
            ids = [k for k in range(ls, le + 1) if toks[k].kind == 'id']
            if any(b == a + 1 for a, b in zip(ids, ids[1:])):
                # a declaration `T name = 0`
                if any(toks[k].text in qtypes for k in ids):
                    t.text = '{0}'
                    count += 1
                continue
            last = None
            for k in range(le, ls - 1, -1):
                if toks[k].text == ']':
                    continue
                if toks[k].kind == 'id':
                    last = toks[k].text
                    break
            # walk back over a trailing [..] to the indexed name
            k = le
            while k >= ls and toks[k].text == ']':
                d = 0
                while k >= ls:
                    if toks[k].text == ']':
                        d += 1
                    elif toks[k].text == '[':
                        d -= 1
                        if d == 0:
                            break
                    k -= 1
                k -= 1
            name = toks[k].text if k >= ls and toks[k].kind == 'id' else None
            if (name in qvars) or (last in qvars) or any(x in qtypes for x in ltxt):
                lhs_text = ' '.join(x for x in ltxt if x)
                t.text = f'(__typeof__({lhs_text})){{0}}'
                count += 1
    return count


# Game identifiers renamed in every game TU: names that collide with the host
# C library, or SDK/newlib calls whose game-side signature differs from glibc's.
RENAME = {
    'dprintf': 'xeno_dprintf',          # game function vs glibc dprintf(int, ...)
    'vfprintf': 'pcgame_vfprintf',      # newlib FILE * stream argument
    '_impure_ptr': 'pcgame_impure_ptr',
}

# EE soft-double routines: the EE passes doubles in 64-bit GPRs, so TUs declare
# them returning `unsigned long long` (raw bits) or `double` interchangeably.
# On i386 those return in different registers; a TU that declares the u64 form
# calls NAME__u64 instead (pc/src/pc_softfloat.c provides both).
SOFT_DOUBLE = {'dpadd', 'dpsub', 'dpmul', 'dpdiv', 'dpcmp', 'dptofp', 'dptoli', 'fptodp',
               'litodp', 'pow', 'sqrt', 'sin', 'cos', 'atan2', 'atof', 'acos', 'tan',
               'atan', 'asin', 'exp', 'log', 'fabs', 'floor', 'ceil', 'fmod'}


def rename_identifiers(toks, origin):
    n = len(toks)
    u64_names = set()
    for i in range(n - 3):
        if toks[i].text in SOFT_DOUBLE and toks[i + 1].text == '(' and origin[i][0]:
            j = i - 1
            while j >= 0 and toks[j].kind == 'marker':
                j -= 1
            # `unsigned long long NAME (` (the long rewrite already ran)
            if j >= 1 and toks[j].text in ('long long', 'long') and \
                    toks[j - 1].text in ('unsigned', 'long', 'long long'):
                k = i + 1
                depth = 0
                # a declaration, not a call: followed by `;` or `)` `;`/`,` after the parens
                m = match_paren(toks, k)
                if m + 1 < n and toks[m + 1].text in (';', ','):
                    u64_names.add(toks[i].text)
            elif j >= 0 and toks[j].text in ('u64', 'DoubleBits'):
                m = match_paren(toks, i + 1)
                if m + 1 < n and toks[m + 1].text in (';', ','):
                    u64_names.add(toks[i].text)
    renamed = {}
    for i, t in enumerate(toks):
        if t.kind != 'id' or not origin[i][0]:
            continue
        if t.text in RENAME:
            renamed[t.text] = RENAME[t.text]
            t.text = RENAME[t.text]
        elif t.text in u64_names:
            renamed[t.text] = t.text + '__u64'
            t.text = t.text + '__u64'
    return renamed


def fix_ee_va_start(toks, origin):
    """The EE va_start idiom, after expansion:
         ((ap) = (va_list)__builtin_next_arg(last) - (8 - __builtin_args_info(2)) * 8)
    __builtin_args_info does not exist on i386: becomes __builtin_va_start(ap, last)."""
    count = 0
    n = len(toks)
    for i in range(n):
        if toks[i].text != '__builtin_args_info' or not origin[i][0]:
            continue
        j = i
        while j > 0 and toks[j].text != '__builtin_next_arg':
            j -= 1
        if toks[j].text != '__builtin_next_arg':
            continue
        a_close = match_paren(toks, j + 1)
        last = ' '.join(t.text for t in toks[j + 2:a_close] if t.kind != 'marker')
        # back over `( va_list )` and `=` to `( ap )`
        k = j - 1
        if toks[k].text == ')':
            d = 0
            while k >= 0:
                if toks[k].text == ')':
                    d += 1
                elif toks[k].text == '(':
                    d -= 1
                    if d == 0:
                        break
                k -= 1
            k -= 1
        if toks[k].text != '=' or toks[k - 1].text != ')':
            continue
        e = k - 1
        d = 0
        while e >= 0:
            if toks[e].text == ')':
                d += 1
            elif toks[e].text == '(':
                d -= 1
                if d == 0:
                    break
            e -= 1
        ap = ' '.join(t.text for t in toks[e + 1:k - 1] if t.kind != 'marker')
        start = e - 1
        if toks[start].text != '(':
            continue
        end = match_paren(toks, start)
        toks[start].text = f'__builtin_va_start({ap}, {last})'
        for x in range(start + 1, end + 1):
            toks[x].text = ''
        count += 1
    return count


def translate_asm(toks, origin, tu_key):
    report = {'translated': 0, 'untranslated': [], 'regvar_dropped': 0}
    asms = list(find_asm(toks))
    for idx, a in enumerate(reversed(asms)):
        if not origin[a.start][0]:
            continue
        if a.is_regvar:
            if a.template.startswith('$'):
                for k in range(a.start, a.end + 1):
                    toks[k].text = ''
                report['regvar_dropped'] += 1
            continue
        uid = f'{len(asms) - idx}'
        _, f, line = origin[a.start]
        try:
            if a.basic and not a.template.strip():
                code = ';'
            else:
                code = translate(a, uid)
            report['translated'] += 1
        except (AsmTranslateError, ValueError, IndexError, KeyError) as ex:
            code = f'pc_ps2_untranslated("{f}", {line})'
            report['untranslated'].append({'file': f, 'line': line, 'error': str(ex),
                                           'template': a.template})
        toks[a.start].text = code
        for k in range(a.start + 1, a.end + 1):
            toks[k].text = ''
            toks[k].pre = '' if '\n' not in toks[k].pre else '\n' * toks[k].pre.count('\n')
    return report


_FLOAT_WORDS = {'float', 'double'}


def _param_class(ptoks, float_types):
    words = [t.text for t in ptoks if t.kind != 'marker']
    if words == ['void'] or not words:
        return None
    if words == ['...']:
        return '.'
    if '*' in words or '(' in words or '[' in words:
        return 'I'
    return 'F' if any(w in _FLOAT_WORDS or w in float_types for w in words) else 'I'


def _split_args(toks, open_idx):
    """Arguments of the parenthesised list at open_idx: (args, commas, close)."""
    close = match_paren(toks, open_idx)
    args, commas, cur, depth = [], [], [], 0
    for t in toks[open_idx + 1:close]:
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        if t.text == ',' and depth == 0:
            args.append(cur)
            commas.append(t)
            cur = []
        else:
            cur.append(t)
    if cur or args:
        args.append(cur)
    return args, commas, close


def _reorder_list(toks, open_idx, perm):
    """Reorders the list at open_idx by perm in place (same token count)."""
    args, commas, close = _split_args(toks, open_idx)
    if len(args) != len(perm) or any(t.kind == 'marker' for a in args for t in a) or not all(args):
        return False
    pres = [a[0].pre for a in args]
    out = []
    for k, src in enumerate(perm):
        a = list(args[src])
        a[0] = Tok(a[0].kind, a[0].text, pres[k])
        if k:
            out.append(commas[k - 1])
        out.extend(a)
    toks[open_idx + 1:close] = out
    return True


def _class_perm(decl, defn):
    """Order of the declared parameters for the definition's float/int order, or None."""
    floats = [k for k, c in enumerate(decl) if c == 'F']
    ints = [k for k, c in enumerate(decl) if c == 'I']
    perm = []
    for c in defn:
        if c == '.':
            break
        pool = floats if c == 'F' else ints
        if not pool:
            return None
        perm.append(pool.pop(0))
    perm += sorted(floats + ints)       # extra arguments the definition does not name
    return perm if perm != list(range(len(decl))) else None


def fix_float_arg_order(toks, origin, db, unit):
    """Rewrite 5: float/int parameter order of prototypes and calls (see the docstring)."""
    if not db:
        return []
    float_types, defined, protos = set(), set(), []
    for s, e, is_def in _statements(toks):
        words = [t.text for t in toks[s:e + 1] if t.kind != 'marker']
        if words and words[0] == 'typedef':
            if any(w in _FLOAT_WORDS for w in words) and '*' not in words and '(' not in words:
                float_types.add(words[-2] if words[-1] == ';' else words[-1])
            continue
        for k in range(s, e):
            t = toks[k]
            if t.kind != 'id' or t.text.startswith('__'):
                continue
            nxt = k + 1
            while nxt < e and toks[nxt].kind == 'marker':
                nxt += 1
            if nxt >= e or toks[nxt].text != '(':
                continue
            prev = k - 1
            while prev >= s and toks[prev].kind == 'marker':
                prev -= 1
            if prev >= s and toks[prev].text in ('(', '*'):
                continue
            if is_def:
                defined.add(t.text)
            elif t.text in db and origin[k][0]:
                protos.append((t.text, nxt))
            break
    fixed = []
    for name, open_idx in protos:
        if name in defined:
            continue
        sigs = db[name]
        defn = sigs.get(unit) or sigs.get('main') or next(iter(sigs.values()))
        args, _, _ = _split_args(toks, open_idx)
        decl = [_param_class(a, float_types) for a in args]
        if not args or None in decl or '.' in decl:
            continue
        perm = _class_perm(decl, defn)
        if not perm:
            continue
        if not _reorder_list(toks, open_idx, perm):
            continue
        calls = 0
        for k in range(len(toks) - 1, -1, -1):
            t = toks[k]
            if t.kind != 'id' or t.text != name or k + 1 >= len(toks) or toks[k + 1].text != '(' or k + 1 == open_idx:
                continue
            prev = k - 1
            while prev >= 0 and toks[prev].kind == 'marker':
                prev -= 1
            if prev >= 0 and toks[prev].text in ('.', '->'):
                continue
            if _reorder_list(toks, k + 1, perm):
                calls += 1
        fixed.append({'function': name, 'declared': ''.join(decl), 'defined': defn, 'calls': calls})
    return fixed


def main():
    args = sys.argv[1:]
    rep_path = None
    if '--report' in args:
        k = args.index('--report')
        rep_path = args[k + 1]
        del args[k:k + 2]
    sigdb = None
    if '--sigdb' in args:
        k = args.index('--sigdb')
        with open(args[k + 1]) as fh:
            sigdb = json.load(fh)
        del args[k:k + 2]
    src_path, out_path = args
    with open(src_path) as fh:
        src = fh.read()
    toks, trailing = tokenize(src)
    origin = annotate_origin(toks)
    rewrite_long_and_ti(toks, origin)
    changed = fix_extern_static(toks, origin)
    const_fixed = fix_const_mismatch(toks, origin)
    quads = fix_quadword(toks, origin)
    renamed = rename_identifiers(toks, origin)
    va_fixed = fix_ee_va_start(toks, origin)
    arg_order = fix_float_arg_order(toks, origin, sigdb, os.path.basename(os.path.dirname(src_path)))
    report = translate_asm(toks, origin, src_path)
    report['float_arg_order'] = arg_order
    report['extern_to_static'] = changed
    report['const_unified'] = const_fixed
    report['quadword_rewrites'] = quads
    report['renamed'] = renamed
    report['ee_va_start'] = va_fixed
    toks, report['lstr_registry'], report['lstr_skipped'] = rewrite_language_strings(toks, origin)
    with open(out_path, 'w') as fh:
        fh.write(untokenize(toks, trailing))
    if rep_path:
        with open(rep_path, 'w') as fh:
            json.dump(report, fh, indent=1)
    for f in arg_order:
        print(f'pcfix: {os.path.basename(src_path)}: {f["function"]} reordered from {f["declared"]} to {f["defined"]} '
              f'({f["calls"]} calls)', file=sys.stderr)
    for u in report['untranslated']:
        print(f'pcfix: untranslated asm at {u["file"]}:{u["line"]}: {u["error"]}', file=sys.stderr)


if __name__ == '__main__':
    main()
