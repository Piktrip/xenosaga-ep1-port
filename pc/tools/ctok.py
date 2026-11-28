"""Minimal C tokenizer for preprocessed game sources (the PC build's rewriter).

Tokens keep their exact text and the whitespace that preceded them, so a token
list can be joined back into equivalent source.  Line markers (`# 12 "file"`)
are kept as single tokens of kind 'marker'.
"""
import re

_TOKEN_RE = re.compile(r'''
    (?P<ws>[ \t\r\f\v]+|\n)
  | (?P<marker>^\#[^\n]*)
  | (?P<comment>/\*.*?\*/|//[^\n]*)
  | (?P<str>L?"(?:\\.|[^"\\\n])*")
  | (?P<chr>L?'(?:\\.|[^'\\\n])*')
  | (?P<num>\.?[0-9](?:[eEpP][+-]|[0-9a-zA-Z_.])*)
  | (?P<id>[A-Za-z_$][A-Za-z0-9_$]*)
  | (?P<punct>\.\.\.|<<=|>>=|->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||\+=|-=|\*=|/=|%=|&=|\^=|\|=|\#\#|[\[\](){}.&*+\-~!/%<>^|?:;=,\#])
''', re.X | re.S | re.M)


class Tok:
    __slots__ = ('kind', 'text', 'pre')

    def __init__(self, kind, text, pre=''):
        self.kind = kind
        self.text = text
        self.pre = pre

    def __repr__(self):
        return f'Tok({self.kind},{self.text!r})'


def tokenize(src):
    toks = []
    pre = []
    pos = 0
    n = len(src)
    at_line_start = True
    while pos < n:
        m = _TOKEN_RE.match(src, pos)
        if not m:
            raise SyntaxError(f'cannot tokenize at {pos}: {src[pos:pos + 40]!r}')
        kind = m.lastgroup
        text = m.group(kind)
        pos = m.end()
        if kind == 'marker' and not at_line_start:
            # '#' inside a line is punctuation (stringize never survives cpp)
            kind = 'punct'
            text = '#'
            pos = m.start() + 1
        if kind in ('ws', 'comment'):
            pre.append(text)
            if text == '\n':
                at_line_start = True
            continue
        at_line_start = False
        toks.append(Tok(kind, text, ''.join(pre)))
        pre = []
        if kind == 'marker':
            at_line_start = False
    trailing = ''.join(pre)
    return toks, trailing


def untokenize(toks, trailing=''):
    out = []
    for t in toks:
        out.append(t.pre)
        out.append(t.text)
    out.append(trailing)
    return ''.join(out)


def match_paren(toks, i, open_='(', close=')'):
    """toks[i] is `open_`; return the index of its matching `close`."""
    depth = 0
    for j in range(i, len(toks)):
        t = toks[j].text
        if t == open_:
            depth += 1
        elif t == close:
            depth -= 1
            if depth == 0:
                return j
    raise SyntaxError('unbalanced ' + open_)


def c_string_value(lit):
    """Decode a C string literal's body (enough for asm templates)."""
    body = lit[1:-1] if lit[0] == '"' else lit[2:-1]
    out = []
    i = 0
    while i < len(body):
        c = body[i]
        if c == '\\' and i + 1 < len(body):
            d = body[i + 1]
            esc = {'n': '\n', 't': '\t', '\\': '\\', '"': '"', "'": "'", '0': '\0', 'r': '\r'}
            if d in esc:
                out.append(esc[d])
                i += 2
                continue
            out.append(d)
            i += 2
            continue
        out.append(c)
        i += 1
    return ''.join(out)
