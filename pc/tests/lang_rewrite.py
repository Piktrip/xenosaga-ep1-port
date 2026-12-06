#!/usr/bin/env python3
"""Check pcfix's C contexts independently of the game sources."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import zlib

PC = Path(__file__).resolve().parents[1]
C = r'''
#define PREFIX "\x0c\x22\0\x55"
struct Text { const char *line[2]; char field[8]; };
struct Text records[] = {
    { {
        PREFIX
        "Macro tail", "Pointer table"
    }, "Field" }
};
char matrix[2][8] = { "Row one", "Row two" };
const char named[] = "Joined " "array";
char short_text[] = "A";
char __attribute__((section("test_data"))) attribute_data;
int fn(const char **out)
{
    char local_array[] = "Stack array";
    static const char *local_static = "Static initializer";
    const char *ptrs[] = { "Local pointer", "Second pointer" };
    void helper(void) { *out = "Nested function"; }
    helper();
    *out = "Runtime call";
    return (sizeof "Size operand") + sizeof("Bracketed size") +
        sizeof ((struct Text){ .field = "Literal" }) +
        sizeof(local_array) + sizeof(local_static) + (ptrs[0] != 0);
}
const void *array_addr(void) { return &("Array address"); }
'''


def crc(text):
    return f'{zlib.crc32(text):08x}'


def main():
    with tempfile.TemporaryDirectory(prefix='pc-test-rewrite-') as tmp:
        tmp = Path(tmp)
        (tmp / 'src').mkdir()
        (tmp / 'src/context.c').write_text(C)
        subprocess.run(['gcc', '-m32', '-std=gnu89', '-E', '-include', str(PC / 'include/pc_prelude.h'),
                        'src/context.c', '-o', 'input.i'], cwd=tmp, check=True)
        subprocess.run([sys.executable, '-B', str(PC / 'tools/pcfix.py'),
                        'input.i', 'output.i', '--report', 'report.json'], cwd=tmp, check=True)
        subprocess.run(['gcc', '-m32', '-std=gnu89', '-Wall', '-Wextra', '-Werror',
                        '-fno-pie', '-x', 'cpp-output', '-c', 'output.i', '-o', 'output.o'],
                       cwd=tmp, check=True)
        report = json.loads((tmp / 'report.json').read_text())
        rows = [r for r in report['lstr_registry'] if r['file'] == 'src/context.c']
        for original, sym, func in [
                (b'Joined array', 'named', None), (b'Field', None, None),
                (b'Row one', None, None), (b'Row two', None, None),
                (b'\x0c\x22\0\x55Macro tail', None, None), (b'Macro tail', None, None),
                (b'Pointer table', None, None), (b'Local pointer', None, 'fn'),
                (b'Second pointer', None, 'fn'), (b'Runtime call', None, 'fn'),
                (b'Nested function', None, 'fn')]:
            assert any(r['symbol'] == sym and r['function'] == func and [0, crc(original)] in r['segments']
                       for r in rows), (original, sym, func)
        assert len(rows) == 11
        out = (tmp / 'output.i').read_text()
        for spelling in ('"Stack array"', '"Static initializer"', '"Size operand"', '"Bracketed size"',
                         '"Literal"', '"Array address"', '"test_data"', '"Row one"', '"Field"'):
            assert out.count(spelling) == 1, spelling
        assert 'matrix[0]' in out and 'records[0].field' in out
        print('String rewrite test passed (11 registry records, unsafe contexts unchanged)')


if __name__ == '__main__':
    main()
