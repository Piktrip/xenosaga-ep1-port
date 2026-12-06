"""Conservative C context checks for the PC language string registry."""

import json
import re
import zlib
from pathlib import Path

from ctok import Tok

_ID = re.compile(r'[A-Za-z_$][A-Za-z0-9_$]*\Z')
_LETTERS = re.compile(rb'[A-Za-z]{2}')
_ESCAPE = re.compile(r'\\([0-7]{1,3}|x[0-9a-fA-F]+|u[0-9a-fA-F]{4}|U[0-9a-fA-F]{8}|.)')
_SIMPLE = dict(zip("abfnrtv\\\"'?eE", b"\a\b\f\n\r\t\v\\\"'?\x1b\x1b"))
_QUAL = {'const', 'volatile', 'restrict', '__const', '__const__', '__volatile',
         '__volatile__', '__restrict', '__restrict__', '_Atomic'}
_STORAGE = {'static', 'extern', 'register', 'auto', 'typedef', 'inline',
            '__inline', '__inline__', '__extension__', '_Thread_local', '__thread'}
_BASIC = {'void', 'char', 'short', 'int', 'long', 'signed', 'unsigned', 'float',
          'double', '_Bool', '_Complex', '__int128'}
_ATTR = {'__attribute__', '__attribute', '__declspec'}
_UNEVALUATED = _ATTR | {'asm', '__asm', '__asm__', '_Static_assert', 'static_assert', '_Alignas',
                        'sizeof', '_Alignof', '__alignof', '__alignof__', 'typeof',
                        '__typeof', '__typeof__', '_Generic', '__builtin_object_size',
                        '__builtin_dynamic_object_size', '__builtin_constant_p',
                        '__builtin_choose_expr', '__builtin_offsetof',
                        '__builtin_types_compatible_p', '__builtin_tgmath',
                        '__builtin_classify_type'}
_CONTROL = {'if', 'while', 'for', 'switch'}
_SOURCE_TOKEN = re.compile(
    r'(?P<pp>^[ \t]*\#(?:\\\n|[^\n])*)|(?P<comment>/\*.*?\*/|//[^\n]*)'
    r"""|(?P<string>"(?:\\.|[^"\\])*")|(?:'(?:\\.|[^'\\])*')|\S""", re.M | re.S)


def fingerprints(raw):
    """NUL-separated segment CRCs, including renderer control operands."""
    data = raw + b'\0'
    pairs = set()
    operands = (0, 1, 1, 1, 1, 1, 3, 0, 0, 0, 0, 0, 3, 1, 5, 3,
                5, 6, 2, 2, 0, 0, 0, 7, 1, 1, 0, 1, 0, 0, 0, 0)
    for mode in ('plain', 'font', 'tag'):
        start = i = 0
        while i < len(data):
            c = data[i]
            remaining = len(data) - i
            n = 1
            if not c:
                pairs.add((start, f'{zlib.crc32(data[start:i]):08x}'))
                start = i + 1
            elif mode == 'tag' and c == 3:
                n = 2
            elif mode == 'font':
                if c == 8 and remaining > 1:
                    flags = data[i + 1]
                    n = 2 + sum(size for bit, size in enumerate((2, 2, 3, 2, 2)) if flags & (1 << bit))
                elif c == 0x15 and remaining > 1:
                    n = 2 + data[i + 1]
                elif c == 0x1e and remaining > 1 and data[i + 1] < 4:
                    n = 2
                elif c < 0x20:
                    n += operands[c]
            i += n
    return sorted(pairs)


def decode(lit):
    """Bytes GCC will store for an ordinary narrow literal (UTF-8 input)."""
    body = lit[1:-1]
    result = bytearray()
    last = 0
    for m in _ESCAPE.finditer(body):
        result += body[last:m.start()].encode('utf-8')
        esc = m[1]
        if esc[0] in '01234567':
            result.append(int(esc, 8) & 255)
        elif esc.startswith('x') and len(esc) > 1:
            result.append(int(esc[1:], 16) & 255)
        elif esc[0] in 'uU' and len(esc) > 1:
            result += chr(int(esc[1:], 16)).encode('utf-8')
        elif esc in _SIMPLE:
            result.append(_SIMPLE[esc])
        else:
            result += esc.encode('utf-8')
        last = m.end()
    return bytes(result) + body[last:].encode('utf-8')


class Rewrite:
    def __init__(self, toks, origin):
        # Keep line markers in the output, not in the C grammar.
        self.toks = toks
        self.orig = origin
        self.idx = [i for i, t in enumerate(toks) if t.kind != 'marker' and t.text]
        self.ts = [toks[i].text for i in self.idx]
        self.end = {}
        self.aliases = {}
        self.tags = {}
        self.registry = []
        self.skipped = []
        self.handled = set()
        self.source_runs = {}
        self.before = {}
        self.after = {}
        stack = []
        for i, t in enumerate(self.ts):
            if t in ('(', '[', '{'):
                stack.append(i)
            elif t in (')', ']', '}') and stack:
                self.end[stack.pop()] = i

    def top(self, lo, hi):
        while lo < hi:
            yield lo
            lo = self.end.get(lo, lo) + 1

    def split(self, lo, hi, sep=','):
        for i in self.top(lo, hi):
            if self.ts[i] == sep:
                yield lo, i
                lo = i + 1
        if lo < hi:
            yield lo, hi

    def ident(self, i):
        return i < len(self.ts) and _ID.fullmatch(self.ts[i])

    def attr_end(self, i, hi):
        if i + 1 < hi and self.ts[i] in _ATTR and self.ts[i + 1] == '(':
            return self.end[i + 1] + 1
        return i

    def spec(self, lo, hi, define=False):
        """Read a type specifier. Shapes are char, scalar, pointer, array or record."""
        t = self.ts
        i = lo
        ty = None
        storage = set()
        while i < hi:
            attr = self.attr_end(i, hi)
            if attr != i:
                i = attr
            elif t[i] in _QUAL or t[i] in _STORAGE:
                storage.add(t[i])
                i += 1
            elif t[i] in _BASIC and (ty is None or ty[0] in ('char', 'scalar')):
                ty = ('char',) if t[i] == 'char' else ty or ('scalar',)
                i += 1
            elif ty is None and t[i] in ('struct', 'union', 'enum'):
                kind = t[i]
                i += 1
                tag = None
                if i < hi and self.ident(i):
                    tag = (kind, t[i])
                    i += 1
                if i < hi and t[i] == '{':
                    end = self.end[i]
                    if define and kind != 'enum':
                        fields = []
                        for s, e in self.split(i + 1, end, ';'):
                            field, f, _ = self.spec(s, e, True)
                            if field is None:
                                fields = None
                                break
                            for a, b in self.split(f, e):
                                name, shape = self.decl(a, b, field)
                                if not name:
                                    fields = None
                                    break
                                fields.append((name, shape))
                            if fields is None:
                                break
                        if fields:
                            ty = (kind, fields)
                            if tag:
                                self.tags[tag] = ty
                    i = end + 1
                elif define or tag:
                    ty = self.tags.get(tag)
                ty = ty or ('opaque',)
            elif ty is None and t[i] in self.aliases:
                ty = self.aliases[t[i]]
                i += 1
            else:
                break
        return ty, i, storage

    def decl(self, lo, hi, ty):
        """Simple object declarators only, including arrays of pointers."""
        t = self.ts
        i = lo
        while i < hi and t[i] == '*':
            ty = ('pointer',)
            i += 1
            while i < hi and t[i] in _QUAL:
                i += 1
        if i >= hi or not self.ident(i):
            return None, None
        name = t[i]
        i += 1
        while i < hi:
            attr = self.attr_end(i, hi)
            if attr != i:
                i = attr
            elif t[i] == '[':
                ty = ('array', ty)
                i = self.end[i] + 1
            elif t[i] == ':' and i + 1 < hi:
                return name, ('opaque',)  # bit field
            else:
                return None, None
        return name, ty

    def strings(self, lo, hi):
        while lo < hi and self.toks[self.idx[lo]].kind == 'str':
            lo += 1
        return lo

    def macro_prefix(self, lo, hi, file):
        """Find a source-spelled suffix after a macro emitted leading bytes.

        The pack scanner sees the spelled literal, not the macro. Keep the
        complete C literal in one buffer, and register the suffix separately.
        """
        spelling = self.ts[lo:hi]
        if len(spelling) < 2:
            return 0
        if file not in self.source_runs:
            try:
                source = Path(file).read_text(encoding='utf-8')
            except (OSError, UnicodeError):
                source = ''
            runs = set()
            items = []
            pos = line = 0
            for m in _SOURCE_TOKEN.finditer(source):
                line += source.count('\n', pos, m.start())
                pos = m.start()
                if m.lastgroup == 'comment':
                    continue
                if m.lastgroup == 'string':
                    items.append(m[0])
                    if len(items) == 1:
                        first = line + 1
                elif items:
                    runs.add((first, tuple(items)))
                    items = []
            if items:
                runs.add((first, tuple(items)))
            self.source_runs[file] = runs
        runs = self.source_runs[file]
        if (self.orig[self.idx[lo]][2], tuple(spelling)) in runs:
            return 0
        for i in range(1, len(spelling)):
            if (self.orig[self.idx[lo + i]][2], tuple(spelling[i:])) in runs:
                return sum(len(decode(x)) for x in spelling[:i])
        return 0

    def literal(self, lo, hi, sym=None, reason=None, target=None):
        i = self.idx[lo]
        file = self.orig[i][1]
        file = file[2:] if file.startswith('./') else file
        if not file.startswith('src/'):
            return
        self.handled.add(lo)
        spelling = self.ts[lo:hi]
        if any(not x.startswith('"') for x in spelling):
            return
        try:
            raw = b''.join(decode(x) for x in spelling)
        except (ValueError, UnicodeError):
            return
        row = dict(file=file, function=self.func, symbol=sym, line=self.orig[i][2])
        # These fingerprints are only diagnostics. The loader checks live bytes.
        row['segments'] = fingerprints(raw)
        if not _LETTERS.search(raw):
            self.skipped.append(dict(row, reason='no two consecutive ASCII letters'))
            return
        if any(self.orig[self.idx[k]][1] != self.orig[i][1] for k in range(lo, hi)):
            reason = 'mixed source origins'
        if reason:
            self.skipped.append(dict(row, reason=reason))
            return
        num = len(self.registry)
        name = target or sym or f'__pc_lstr_{num}'
        cap = f'sizeof {name}' if target or sym else ((len(raw) + 8) & ~7) + 8
        prefix = 0
        if not target and not sym:
            prefix = self.macro_prefix(lo, hi, file)
            # Keep the new buffers out of the game's layout-sensitive .data.
            self.before.setdefault(self.start, []).append(
                f'static char {name}[{cap}] __attribute__((section("pc_lstr_buf"))) = '
                f'{" ".join(spelling)};')
            self.toks[i].text = name
            for k in range(lo + 1, hi):
                self.toks[self.idx[k]].text = ''
        self.register(row, name, cap)
        if prefix:
            self.register(dict(row, segments=fingerprints(raw[prefix:])), f'{name} + {prefix}', cap - prefix)

    def register(self, row, name, cap):
        file, sym = row['file'], row['symbol']
        self.after.setdefault(self.stop, []).append(
            f'static const struct PcLangString __pc_lreg_{len(self.registry)} '
            '__attribute__((used, section("pc_lstr"), aligned(4))) = '
            f'{{ {json.dumps(file)}, {json.dumps(self.func) if self.func else "0"}, '
            f'{json.dumps(sym) if sym else "0"}, (char *)({name}), {cap} }};')
        # Refuse to claim an inferred extent for a named array in the report.
        self.registry.append(dict(row, cap=cap if isinstance(cap, int) else None))

    def leave(self, lo, hi, reason):
        while lo < hi:
            end = self.strings(lo, hi)
            if end > lo:
                if lo not in self.handled:
                    self.literal(lo, end, reason=reason)
                lo = end
            else:
                lo += 1

    def init(self, lo, hi, ty, sym=None, local=False, target=None):
        """Walk explicit braces of a known initializer."""
        t = self.ts
        if hi <= lo:
            return
        if self.strings(lo, hi) == hi:
            if ty[0] == 'pointer':
                self.literal(lo, hi)
            elif ty == ('array', ('char',)) and (sym or target):
                if local:
                    self.literal(lo, hi, sym, reason='block-scope character array')
                else:
                    # The literal still initializes the array. Only register
                    # its existing storage, with no change to the layout.
                    self.literal(lo, hi, sym, target=target)
            else:
                self.leave(lo, hi, 'embedded array initializer' if ty[0] == 'array'
                           else 'unproven initializer type')
            return
        if t[lo] != '{' or self.end[lo] != hi - 1:
            if local and ty[0] == 'pointer':
                self.expr(lo, hi)
            else:
                self.leave(lo, hi, 'unproven initializer expression')
            return
        items = list(self.split(lo + 1, hi - 1))
        if ty == ('array', ('char',)) and len(items) == 1:
            self.init(*items[0], ty, sym, local, target)
        elif ty[0] in ('array', 'struct', 'union'):
            ix = 0
            for a, b in items:
                # A single array/field designator is enough for the explicit
                # braces here. Leave chained designators and brace elision alone.
                if t[a] == '[' and ty[0] == 'array' and self.end[a] + 1 < b and t[self.end[a] + 1] == '=':
                    close = self.end[a]
                    # Do not compute later element addresses from an
                    # unfamiliar designator (including GNU ranges).
                    if close == a + 2 and re.fullmatch(r'0|[1-9][0-9]*', t[a + 1]):
                        ix = int(t[a + 1])
                    else:
                        target = None
                    a = close + 2
                elif t[a] == '.' and ty[0] != 'array' and a + 2 < b and t[a + 2] == '=':
                    ix = next((k for k, (name, _) in enumerate(ty[1]) if name == t[a + 1]), len(ty[1]))
                    a += 3
                item = ty[1] if ty[0] == 'array' else ty[1][ix][1] if ix < len(ty[1]) else None
                if item is None or a >= b:
                    break
                if item[0] in ('array', 'struct', 'union', 'opaque') and t[a] != '{' and not (
                        item == ('array', ('char',)) and self.strings(a, b) == b):
                    # A brace-elided aggregate can consume several elements.
                    self.leave(a, hi, 'brace elision or unproven field type')
                    break
                sub = None
                if target:
                    sub = f'{target}[{ix}]' if ty[0] == 'array' else f'{target}.{ty[1][ix][0]}'
                self.init(a, b, item, local=local, target=sub)
                ix += 1
        else:
            self.leave(lo, hi, 'unproven initializer type')

    def expr(self, lo, hi):
        """Recurse into runtime expressions, not into type or constant operands."""
        t = self.ts
        while lo < hi:
            tok = t[lo]
            end = self.strings(lo, hi)
            if end > lo:
                self.literal(lo, end)
                lo = end
            elif tok in _UNEVALUATED:
                start = lo
                lo += 1
                if tok in ('asm', '__asm', '__asm__'):
                    self.leave(start, hi, 'asm statement')
                    return
                if lo < hi and t[lo] == '(':
                    lo = self.end[lo] + 1
                else:
                    # An unparenthesized unary operand may include postfix
                    # operators or casts. Leave the rest of the expression.
                    lo = hi
                self.leave(start, lo, f'{tok} operand')
                if tok in {'sizeof', '_Alignof', '__alignof', '__alignof__'} and lo < hi and t[lo] == '{':
                    self.leave(lo, self.end[lo] + 1, 'compound literal')
                    lo = self.end[lo] + 1
            elif tok == '&' and lo + 1 < hi:
                # Do not change the type of an array whose address is taken.
                end = self.strings(lo + 1, hi)
                if end > lo + 1:
                    self.leave(lo + 1, end, 'array address operand')
                    lo = end
                elif t[lo + 1] == '(':
                    end = self.end[lo + 1] + 1
                    self.leave(lo + 1, end, 'unproven address operand')
                    lo = end
                else:
                    lo += 1
            elif tok in ('[', '{'):
                end = self.end[lo] + 1
                self.leave(lo, end, 'subscript, type or compound initializer')
                lo = end
            elif tok == '(':
                end = self.end[lo]
                self.expr(lo + 1, end)
                lo = end + 1
            else:
                lo += 1

    def local(self, lo, hi):
        if lo >= hi:
            return
        t = self.ts
        ty, i, storage = self.spec(lo, hi, True)
        if ty:
            for a, b in self.split(i, hi):
                eq = next((k for k in self.top(a, b) if t[k] == '='), b)
                name, shape = self.decl(a, eq, ty)
                if name and eq == b and 'typedef' in storage:
                    self.aliases[name] = shape
                elif eq < b and shape and not storage & {'static', 'extern', '_Thread_local', '__thread'}:
                    self.init(eq + 1, b, shape, name if shape == ('array', ('char',)) else None, local=True)
                else:
                    self.leave(a, b, 'local declaration (array, static or unproven type)')
        elif (t[lo] in {'return', '('} or t[lo] in _UNEVALUATED or
              (self.ident(lo) and lo + 1 < hi and t[lo + 1] in {'(', '=', '[', '.', '->'})):
            self.expr(lo, hi)
        elif t[lo] == '*':
            eq = next((k for k in self.top(lo, hi) if t[k] == '='), hi)
            if eq + 1 < hi and self.strings(eq + 1, hi) == hi:
                self.literal(eq + 1, hi)
            else:
                self.leave(lo, hi, 'unproven dereference expression')
        else:
            self.leave(lo, hi, 'unproven statement')

    def body(self, lo, hi):
        typedefs, tags = self.aliases.copy(), self.tags.copy()
        self.statements(lo, hi)
        self.aliases, self.tags = typedefs, tags

    def statements(self, lo, hi):
        t = self.ts
        while lo < hi:
            if t[lo] == '{':
                end = self.end[lo]
                self.body(lo + 1, end)
                lo = end + 1
            elif t[lo] in _CONTROL and lo + 1 < hi and t[lo + 1] == '(':
                end = self.end[lo + 1]
                if t[lo] == 'for':
                    for a, b in self.split(lo + 2, end, ';'):
                        self.local(a, b)
                else:
                    self.expr(lo + 2, end)
                lo = end + 1
            elif t[lo] in {'else', 'do'} or t[lo] == ';':
                lo += 1
            elif t[lo] in {'case', 'default'}:
                # Leave the whole label, skipping ternary colons.
                ternary = 0
                for i in self.top(lo + 1, hi):
                    if t[i] == '?':
                        ternary += 1
                    elif t[i] == ':':
                        if not ternary:
                            self.leave(lo, i, 'case constant')
                            lo = i + 1
                            break
                        ternary -= 1
                else:
                    return
            elif self.ident(lo) and lo + 1 < hi and t[lo + 1] == ':':
                lo += 2
            else:
                assign = False
                for end in self.top(lo, hi):
                    if t[end] == '=':
                        assign = True
                    if t[end] == ';':
                        self.local(lo, end)
                        lo = end + 1
                        break
                    if t[end] == '{' and end > lo and t[end - 1] == ')' and not assign:
                        # GCC nested function; the pack scanner keys its
                        # literals to the surrounding file-scope function.
                        close = self.end[end]
                        self.body(end + 1, close)
                        lo = close + 1
                        break
                else:
                    return

    def run(self):
        t = self.ts
        start = 0
        while start < len(t):
            self.start = self.idx[start]
            self.func = None
            assign = False
            for i in self.top(start, len(t)):
                if t[i] == '=':
                    assign = True
                if t[i] == '{' and i > start and t[i - 1] == ')' and not assign:
                    end = self.end[i]
                    self.stop = self.idx[end]
                    j = start
                    while j < i:
                        attr = self.attr_end(j, i)
                        if attr != j:
                            j = attr
                            continue
                        if j + 1 < i and self.ident(j) and t[j] not in _UNEVALUATED and t[j + 1] == '(':
                            self.func = t[j]
                            break
                        j = self.end.get(j, j) + 1
                    if self.func:
                        self.body(i + 1, end)
                    self.leave(start, end + 1, 'unproven function context')
                    break
                if t[i] == ';':
                    end = i
                    self.stop = self.idx[end]
                    ty, first, storage = self.spec(start, end, True)
                    if ty:
                        for a, b in self.split(first, end):
                            eq = next((k for k in self.top(a, b) if t[k] == '='), b)
                            name, shape = self.decl(a, eq, ty)
                            if name and eq < b:
                                self.init(eq + 1, b, shape, name, target=name)
                            elif name and 'typedef' in storage:
                                self.aliases[name] = shape
                    self.leave(start, end, 'unproven file-scope declaration')
                    break
            else:
                break
            start = end + 1

        # Do not move cpp markers across a declaration. Reset line information
        # after each insertion so later diagnostics still refer to the game TU.
        result = []
        for i, tok in enumerate(self.toks):
            if i in self.before:
                _, file, line = self.orig[i]
                result.append(Tok('generated', '\n' + '\n'.join(self.before[i]) +
                                  f'\n# {line} {json.dumps(file)}\n', tok.pre))
                tok.pre = ''
            result.append(tok)
            if i in self.after:
                _, file, line = self.orig[i]
                result.append(Tok('generated', '\n' + '\n'.join(self.after[i]) +
                                  f'\n# {line} {json.dumps(file)}\n'))
        return result, self.registry, self.skipped


def rewrite(toks, origin):
    return Rewrite(toks, origin).run()
