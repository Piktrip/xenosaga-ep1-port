#!/usr/bin/env python3
"""Summarize a gsreplay XENO_PC_PROFILE file: profsum.py <binary> <file> [top]"""
import collections, struct, subprocess, sys
exe, path = sys.argv[1], sys.argv[2]
top = int(sys.argv[3]) if len(sys.argv) > 3 else 40
data = open(path, 'rb').read()
pairs = list(struct.iter_unpack('<II', data))
addrs = sorted({a for a, _ in pairs})
out = subprocess.run(['addr2line', '-f', '-e', exe] + ['%x' % a for a in addrs], capture_output=True, text=True).stdout.split('\n')
fn = {a: out[i * 2] for i, a in enumerate(addrs)}
tids = collections.Counter(t for _, t in pairs)
print(len(pairs), 'samples;', len(tids), 'threads')
bythread = collections.defaultdict(collections.Counter)
for a, t in pairs:
    bythread[t][fn[a]] += 1
for t, n in tids.most_common(4):
    print('thread', t, n, bythread[t].most_common(6))
tot = collections.Counter(fn[a] for a, _ in pairs)
for f, n in tot.most_common(top):
    print('%6.2f%% %s' % (100.0 * n / len(pairs), f))
