#!/usr/bin/env python3
"""Build a fake linker registry and test pc_lang.c without game code."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import zlib

PC = Path(__file__).resolve().parents[1]
HARNESS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "pc_lang.h"

static const char arr[16] = "Alpha\0\0Beta";
static char first[16] = "Same";
static char second[16] = "Same";
static char wrong_func[16] = "Same";
static char global[8] = "Global";
static char control[16] = "\x0c\x22\0\x55" "Text";
static char short_buf[5] = "Tiny";
static char no_nul[4] = "Full";
static char plain[16] = "Untouched";

#define REG(x, sym, fn) \
    static const struct PcLangString r_##x __attribute__((used, section("pc_lstr"), aligned(4))) \
        = { "src/fake.c", fn, sym, (char *)x, sizeof x }
REG(arr, "arr", NULL);
REG(first, NULL, "fn");
REG(second, NULL, "fn");
REG(wrong_func, NULL, "other");
REG(global, NULL, NULL);
REG(control, NULL, "fn");
REG(short_buf, "short_buf", NULL);
REG(no_nul, "no_nul", NULL);
REG(plain, "plain", NULL);

void pc_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* Read const storage at runtime, not the compiler's copy of its initializer. */
static void expect(const volatile char *bytes, const char *want, size_t n)
{
    while (n--)
        assert(*bytes++ == *want++);
}

int main(int argc, char **argv)
{
    pc_lang_init();
    if (argc > 1) {
        expect(arr, "Alpha\0\0Beta\0\0\0\0", sizeof arr);
        expect(first, "Same\0\0\0\0\0\0\0\0\0\0\0", sizeof first);
        return 0;
    }
    expect(arr, "One\0\0\0\0Two\0\0\0\0\0", sizeof arr);
    expect(first, "Longer\0\0\0\0\0\0\0\0\0", sizeof first);
    expect(second, "Longer\0\0\0\0\0\0\0\0\0", sizeof second);
    expect(global, "New\0\0\0\0", sizeof global);
    expect(control, "Command\0\0\0\0\0\0\0\0", sizeof control);
    expect(wrong_func, "Same\0\0\0\0\0\0\0\0\0\0\0", sizeof wrong_func);
    expect(short_buf, "Tiny", sizeof short_buf);
    expect(no_nul, "Full", sizeof no_nul);
    expect(plain, "Untouched\0\0\0\0\0\0", sizeof plain);
    pc_lang_init();   /* Must do nothing the second time. */
    return 0;
}
"""


def entry(original, data, *, sym=None, func=None, offset=0, slot=16, file='src/fake.c'):
    return {'file': file, 'symbol': sym, 'function': func, 'seg_offset': offset, 'slot': slot,
            'source_crc32': f'{zlib.crc32(original):08x}', 'data': data.hex()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--m32', action='store_true', help='run as i386 instead of using the host ABI')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='pc-test-strings-') as tmp:
        tmp = Path(tmp)
        src, exe, manifest = tmp / 'test.c', tmp / 'test', tmp / 'strings.json'
        src.write_text(HARNESS)
        subprocess.run(['gcc', *(['-m32'] if args.m32 else []), '-O2', '-no-pie', '-D_GNU_SOURCE',
                        '-D_FILE_OFFSET_BITS=64', '-I', str(PC / 'include'), str(src),
                        str(PC / 'src/pc_lang.c'), str(PC / 'src/pc_lang_json.c'), '-o', str(exe)], check=True)
        same = entry(b'Same', b'Longer', func='fn')
        entries = [
            entry(b'Alpha', b'One', sym='arr', slot=7),
            entry(b'Beta', b'Two', sym='arr', offset=7),
            same, same,  # Both must match the original, in both buffers.
            entry(b'Global', b'New', slot=8),
            entry(b'\x0c\x22\0\x55Text', b'Command', func='fn'),
            entry(b'Tiny', b'2long', sym='short_buf'),
            entry(b'Full', b'No', sym='no_nul'),
            entry(b'Wrong CRC', b'No', sym='plain'),
            entry(b'Same', b'No', func='missing'),
            entry(b'Same', b'No', func='fn', file='src/different.c'),
            dict(same, data='x1'),
        ]
        env = dict(os.environ, XENO_PC_LANG='test', XENO_PC_LANG_PACK=str(tmp), XENO_PC_LANG_LOG='1')
        disabled = dict(env)
        del disabled['XENO_PC_LANG_PACK']
        off = subprocess.run([exe, 'unchanged'], env=disabled, check=True, text=True, capture_output=True)
        assert not off.stderr, off.stderr
        # Invalid pack must leave the registry untouched. Escaped text is
        # informational but tests the full JSON reader, including Unicode.
        manifest.write_text('{"format":"other","strings":[]}')
        bad = subprocess.run([exe, 'unchanged'], env=env, check=True, text=True, capture_output=True)
        assert 'invalid strings.json' in bad.stderr, bad.stderr
        manifest.write_text(json.dumps({'format': 'a2t-langpack', 'text': '日本語\0🌏', 'strings': entries}))
        good = subprocess.run([exe], env=env, check=True, text=True, capture_output=True)
        assert good.stderr.count('6 of 12 strings, 4 not found, 1 too long') == 1, good.stderr
        assert '1 invalid entries' in good.stderr, good.stderr
        print('String runtime test passed')
        print(good.stderr, end='')


if __name__ == '__main__':
    main()
