#!/usr/bin/env python3
"""Survey the inline asm of every game TU after preprocessing for the PC build.

    python3 pc/tools/asm_survey.py [--dump]
"""
import collections
import glob
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(__file__))
from ctok import tokenize          # noqa: E402
from asmparse import find_asm      # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
CPP = ['gcc', '-m32', '-E', '-DXENO_PC', '-DSKIP_ASM', '-Ipc/include', '-Iinclude', '-I.']


def tus():
    return sorted(glob.glob('src/main/*.c') + glob.glob('src/ov*/*.c'))


def main():
    os.chdir(ROOT)
    dump = '--dump' in sys.argv
    mnem = collections.Counter()
    mnem_files = collections.defaultdict(set)
    regvars = collections.Counter()
    nstmt = 0
    uniq = collections.Counter()
    for f in tus():
        src = subprocess.run(CPP + [f], capture_output=True, text=True).stdout
        toks, _ = tokenize(src)
        for a in find_asm(toks):
            if a.is_regvar:
                regvars[a.template] += 1
                continue
            nstmt += 1
            uniq[a.template] += 1
            for line in re.split(r'[\n;]', a.template):
                line = line.strip()
                if not line or line.startswith('.') or line.endswith(':'):
                    if line:
                        mnem[line.split()[0]] += 1
                    continue
                m = line.split()[0]
                mnem[m] += 1
                mnem_files[m].add(f)
            if dump:
                print('==', f, a.outputs, a.inputs, a.clobbers)
                print(a.template)
    print('asm statements (expanded):', nstmt, 'unique templates:', len(uniq))
    print('register vars:', dict(regvars))
    for m, c in mnem.most_common():
        print(f'{c:6d} {m:14s} {len(mnem_files[m])} files')


if __name__ == '__main__':
    main()
