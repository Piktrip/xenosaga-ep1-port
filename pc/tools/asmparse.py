"""Find and parse GNU inline-asm statements in a token list (ctok)."""
from ctok import match_paren, c_string_value, untokenize

ASM_KW = {'__asm__', '__asm', 'asm'}
QUAL_KW = {'__volatile__', '__volatile', 'volatile', 'goto', 'inline'}


class Operand:
    def __init__(self, name, constraint, expr_toks):
        self.name = name
        self.constraint = constraint
        self.expr_toks = expr_toks

    @property
    def expr(self):
        return untokenize(self.expr_toks).strip()

    def __repr__(self):
        return f'Operand({self.name},{self.constraint!r},{self.expr!r})'


class AsmStmt:
    def __init__(self):
        self.start = self.end = None      # token index range [start, end]
        self.template = ''
        self.outputs = []
        self.inputs = []
        self.clobbers = []
        self.volatile = False
        self.basic = False                # no colon sections
        self.is_regvar = False            # `register T x asm("reg")`


def _split_top(toks, sep):
    parts, cur, depth = [], [], 0
    for t in toks:
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        if depth == 0 and t.text == sep and t.kind == 'punct':
            parts.append(cur)
            cur = []
        else:
            cur.append(t)
    parts.append(cur)
    return parts


def _parse_operands(toks):
    ops = []
    if not toks:
        return ops
    for part in _split_top(toks, ','):
        if not part:
            continue
        i = 0
        name = None
        if part[0].text == '[':
            name = part[1].text
            i = 3
        cons = ''
        while i < len(part) and part[i].kind == 'str':
            cons += c_string_value(part[i].text)
            i += 1
        assert part[i].text == '(', part
        j = match_paren(part, i)
        ops.append(Operand(name, cons, part[i + 1:j]))
    return ops


def find_asm(toks):
    """Yield AsmStmt for every asm construct (statements and register vars)."""
    i = 0
    n = len(toks)
    while i < n:
        t = toks[i]
        if t.kind == 'id' and t.text in ASM_KW:
            a = AsmStmt()
            a.start = i
            j = i + 1
            while j < n and toks[j].text in QUAL_KW:
                if 'volatile' in toks[j].text:
                    a.volatile = True
                j += 1
            if j >= n or toks[j].text != '(':
                i += 1
                continue
            k = match_paren(toks, j)
            inner = toks[j + 1:k]
            sections = _split_top(inner, ':')
            tmpl = ''
            for s in sections[0]:
                if s.kind == 'str':
                    tmpl += c_string_value(s.text)
            a.template = tmpl
            a.basic = len(sections) == 1
            if len(sections) > 1:
                a.outputs = _parse_operands(sections[1])
            if len(sections) > 2:
                a.inputs = _parse_operands(sections[2])
            if len(sections) > 3:
                a.clobbers = [c_string_value(s.text) for s in sections[3] if s.kind == 'str']
            a.end = k
            # register variable: preceded by a declarator identifier, followed by ; , = or )
            prev = toks[i - 1] if i else None
            nxt = toks[k + 1] if k + 1 < n else None
            if a.basic and prev is not None and (prev.kind == 'id' or prev.text == ']') and \
                    nxt is not None and nxt.text in (';', ',', '=', ')'):
                a.is_regvar = True
            yield a
            i = k + 1
            continue
        i += 1
