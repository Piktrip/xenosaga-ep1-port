#!/usr/bin/env python3
"""Find calls whose prototype orders float and integer parameters differently
from the function's definition (PC build).

The EE passes float arguments in $f12.. and integer/pointer arguments in
$a0.. independently, so a decompiled TU may declare `f(int *p, float x)` for
a function defined as `f(float x, int *p)` and still match the PS2 binary.
On i386 every argument goes on the stack in order, so such calls scramble
their arguments. The same goes for calls through unprototyped declarations
(`f()`) of functions taking float: the floats are promoted to double.

Usage: sigscan.py TU.i...  [--json out.json]   report the mismatches
       sigscan.py --db DB.json TU.i...        write the definitions' parameter
                                               classes for pcfix (only when changed)
Reads the preprocessed TUs (before pcfix): build-pc/obj/<unit>/<tu>.i.
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(__file__))
from ctok import tokenize, match_paren  # noqa: E402

FLOAT_WORDS = {'float', 'double'}


def significant(toks):
    return [t for t in toks if t.kind not in ('ws', 'comment', 'marker')]


def split_params(ptoks):
    params, cur, depth = [], [], 0
    for t in ptoks:
        if t.text in '([{':
            depth += 1
        elif t.text in ')]}':
            depth -= 1
        if t.text == ',' and depth == 0:
            params.append(cur)
            cur = []
        else:
            cur.append(t)
    if cur:
        params.append(cur)
    return params


def classify(param, float_types):
    words = [t.text for t in param]
    if words == ['void']:
        return None
    if words == ['...']:
        return '.'
    if '*' in words or '(' in words or '[' in words:
        return 'I'
    if any(w in FLOAT_WORDS or w in float_types for w in words):
        return 'F'
    return 'I'


def scan_calls(body):
    """Yields (name, argc) for each call `name(args)` in a function body."""
    for k in range(len(body) - 1):
        t = body[k]
        if t.kind != 'id' or body[k + 1].text != '(' or t.text.startswith('__'):
            continue
        if k > 0 and body[k - 1].text in ('.', '->'):
            continue
        close = match_paren(body, k + 1)
        inner = body[k + 2:close]
        argc = len(split_params(inner)) if inner else 0
        prev = body[k - 1].text if k > 0 else ';'
        nxt = body[close + 1].text if close + 1 < len(body) else ';'
        used = not (prev in (';', '{', '}', ')', 'else', ':') and nxt == ';')
        yield t.text, argc, used


CALLS = []      # (tu path, function name, argc) filled by scan_tu
RETURNS = []    # (name, 'def'|'decl', return class V/F/I, is_static), in scan order
RET_TU = []     # the TU path of each RETURNS entry


def scan_tu(path):
    """Yields (name, kind, sig, is_static) for top-level function declarators."""
    toks = significant(tokenize(open(path, encoding="latin-1").read())[0])
    float_types = set()
    i, n = 0, len(toks)
    stmt = []
    while i < n:
        t = toks[i]
        if t.text == '{':
            # a function body (or an aggregate initializer / struct body at top level)
            j = match_paren(toks, i, '{', '}')
            is_def = len(stmt) >= 3 and stmt[-1].text == ')'
            if is_def:
                for name, argc, used in scan_calls(toks[i + 1:j]):
                    CALLS.append((path, name, argc, used))
                yield from declarators(stmt, float_types, True)
                stmt = []
            else:
                stmt.extend(toks[i:j + 1])
            i = j + 1
            continue
        if t.text == ';':
            if stmt and stmt[0].text == 'typedef':
                words = [x.text for x in stmt]
                if any(w in FLOAT_WORDS for w in words) and '*' not in words and '(' not in words:
                    float_types.add(words[-1])
            else:
                yield from declarators(stmt, float_types, False)
            stmt = []
            i += 1
            continue
        stmt.append(t)
        i += 1


def declarators(stmt, float_types, is_def):
    words = [t.text for t in stmt]
    if not words or words[0] in ('typedef',) or '=' in words and not is_def:
        return
    is_static = 'static' in words
    k = 0
    while k < len(stmt) - 1:
        t = stmt[k]
        if (t.kind == "id" and not t.text.startswith("__") and stmt[k + 1].text == "(" and
                (k == 0 or stmt[k - 1].text not in ("(", "*"))):
            close = match_paren(stmt, k + 1)
            inner = stmt[k + 2:close]
            if not inner:
                sig = None          # unprototyped
            else:
                sig = ''.join(c for c in (classify(p, float_types) for p in split_params(inner)) if c)
            prefix = [x.text for x in stmt[:k]]
            if k > 0 and stmt[k - 1].text == '*':
                ret = 'I'
            elif 'void' in prefix:
                ret = 'V'
            elif any(w in FLOAT_WORDS or w in float_types for w in prefix):
                ret = 'F'
            else:
                ret = 'I'
            RETURNS.append((t.text, 'def' if is_def else 'decl', ret, is_static))
            yield (t.text, 'def' if is_def else 'decl', sig, is_static)
            if is_def:
                return
            # skip to the next top-level comma (another declarator) or the end
            k = close + 1
            depth = 0
            while k < len(stmt) and not (stmt[k].text == ',' and depth == 0):
                if stmt[k].text in '([{':
                    depth += 1
                elif stmt[k].text in ')]}':
                    depth -= 1
                k += 1
            k += 1
            continue
        k += 1


def main():
    argv = sys.argv[1:]
    opts = {}
    for flag in ('--json', '--db'):
        if flag in argv:
            k = argv.index(flag)
            opts[flag] = argv[k + 1]
            del argv[k:k + 2]
    args = [a for a in argv if not a.endswith('.pc.i')]
    short_calls = '--short-calls' in args
    if short_calls:
        args.remove('--short-calls')
    void_returns = '--void-returns' in args
    if void_returns:
        args.remove('--void-returns')
    defs = {}       # name -> {unit: sig}
    decls = []      # (unit, tu, name, sig)
    for path in args:
        unit = os.path.basename(os.path.dirname(path))
        tu = os.path.basename(path)
        before = len(RETURNS)
        for name, kind, sig, is_static in scan_tu(path):
            if kind == 'def' and not is_static:
                defs.setdefault(name, {})[unit] = (sig, tu)
            elif kind == 'decl' and not is_static:
                decls.append((unit, tu, name, sig))
        RET_TU.extend([path] * (len(RETURNS) - before))
    if '--db' in opts:
        db = {name: {u: v[0] for u, v in d.items() if v[0] is not None} for name, d in sorted(defs.items())}
        text = json.dumps({k: v for k, v in db.items() if v}, indent=0, sort_keys=True)
        try:
            old = open(opts['--db']).read()
        except OSError:
            old = None
        if old != text:            # ninja restat: unchanged db -> no pcfix reruns
            with open(opts['--db'], 'w') as fh:
                fh.write(text)
        return
    if void_returns:
        # functions defined void whose value other TUs use: on the EE the caller
        # read whatever the callee's last call left in $v0 / $f0
        def_ret = {}
        for (name, kind, ret, st), path in zip(RETURNS, RET_TU):
            if kind == 'def' and not st:
                def_ret[name] = ret
        seen = set()
        used_in = {(path, name) for path, name, argc, used in CALLS if used}
        for (name, kind, ret, st), path in zip(RETURNS, RET_TU):
            if kind == 'decl' and def_ret.get(name) == 'V' and ret != 'V' and (path, name) in used_in:
                key = (os.path.basename(path), name)
                if key not in seen:
                    seen.add(key)
                    print(f'void-return  {os.path.basename(os.path.dirname(path))}/{key[0]}: {name} declared returning {ret}, value used')
        print(f'{len(seen)} void-return mismatches', file=sys.stderr)
        return
    if short_calls:
        # calls passing fewer arguments than the definition takes: on the EE the
        # missing ones were whatever the caller's argument registers still held
        seen = set()
        for path, name, argc, used in CALLS:
            d = defs.get(name)
            if not d:
                continue
            unit = os.path.basename(os.path.dirname(path))
            dsig = (d.get(unit) or d.get('main') or next(iter(d.values())))[0]
            if dsig is None or '.' in dsig:
                continue
            if argc < len(dsig) and (path, name, argc) not in seen:
                seen.add((path, name, argc))
                print(f'short-call   {unit}/{os.path.basename(path)}: {name} with {argc} of {len(dsig)} arguments')
        print(f'{len(seen)} short calls', file=sys.stderr)
        return
    issues = []
    seen = set()
    for unit, tu, name, sig in decls:
        d = defs.get(name)
        if not d:
            continue
        dsig, dtu = d.get(unit) or d.get('main') or next(iter(d.values()))
        if dsig is None:
            continue
        key = (unit, tu, name)
        if key in seen:
            continue
        if sig is None:
            if 'F' in dsig:
                seen.add(key)
                issues.append(dict(unit=unit, tu=tu, name=name, decl=None, defn=dsig, def_tu=dtu, kind='unprototyped'))
            continue
        a, b = sig.replace('.', ''), dsig.replace('.', '')
        if a != b and 'F' in a + b:
            seen.add(key)
            same_classes = a.count('F') == b.count('F') and a.count('I') == b.count('I')
            issues.append(dict(unit=unit, tu=tu, name=name, decl=sig, defn=dsig, def_tu=dtu,
                               kind='reordered' if same_classes else 'arity'))
    for x in issues:
        print(f"{x['kind']:12} {x['unit']}/{x['tu']}: {x['name']} declared {x['decl']} defined {x['defn']} ({x['def_tu']})")
    print(f'{len(issues)} mismatches', file=sys.stderr)
    if '--json' in opts:
        with open(opts['--json'], 'w') as fh:
            json.dump(issues, fh, indent=1)


if __name__ == '__main__':
    main()
