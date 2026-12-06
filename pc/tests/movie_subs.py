#!/usr/bin/env python3
"""Exercise the language pack reader, cue timing, and RGB overlay without i386."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

PC = Path(__file__).resolve().parents[1]
HARNESS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pc_movie_subs.h"
#include "pc_movie_font.h"

void pc_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* Stand-ins for the game font and GS addresses. The real compositor still
 * reads the packed glyph, draws its outline, and positions both rows. */
int pc_movie_caption_prefix(char *dst)
{
    dst[0] = 13;
    dst[1] = 3;
    return 2;
}

int pc_font_movie_width(const char *line)
{
    assert(line[0] == 13 && line[1] == 3);
    if (!strcmp(line + 2, "f#3c")) return 300;
    assert(!strcmp(line + 2, "B") || !strcmp(line + 2, "N"));
    return 40;
}

int pc_font_movie_draw(char *line, int x, int y)
{
    const unsigned char glyph[] = { 12 };
    int width = pc_font_movie_width(line);

    assert(x == (512 - width) / 2);
    pc_movie_sub_glyph(glyph, 1, 0, 0, 1, 1, x + width / 2, y, 1, 1, 1);
    return 26;
}

uint32_t gs_addr32_ct(uint32_t bp, uint32_t bw, int x, int y) { return y * 320 + x; }
uint32_t gs_addr4_t4(uint32_t bp, uint32_t bw, int x, int y) { return y * 640 + x; }

static void check_box(PcMovieBox b, int l, int t, int r, int d)
{
    assert(b.x0 == l && b.y0 == t && b.x1 == r && b.y1 == d);
}

static void test_math(void)
{
    PcMovieBox cue = { 118, 338, 394, 396 };
    PcMovieBox offset = { 20, 1, 24, 447 };
    PcMovieBox roi = { 1, 1, 4, 4 };
    uint8_t px[5 * 5 * 4], buf[3 * 3 * 4];
    int x, y, c;

    check_box(pc_movie_sub_box(cue, 100, 512, 448), 118, 338, 394, 396);
    check_box(pc_movie_sub_box(cue, 300, 512, 448), 98, 338, 414, 396);
    check_box(pc_movie_sub_box(cue, 300, 1024, 896), 196, 676, 828, 792);
    check_box(pc_movie_sub_box(cue, 700, 1920, 1080), 0, 814, 1920, 955);
    check_box(pc_movie_sub_box(offset, 0, 15, 17), 7, 0, 8, 17);
    memset(px, 200, sizeof(px));
    pc_movie_sub_blur(px, 5, 5, roi, buf);
    for (y = 0; y < 5; y++)
        for (x = 0; x < 5; x++)
            for (c = 0; c < 4; c++)
                assert(px[(y * 5 + x) * 4 + c] ==
                       ((x >= 1 && x < 4 && y >= 1 && y < 4 && c != 3) ? 110 : 200));
    /* At reference size the impulse spreads in both axes, including diagonals. */
    {
        static uint8_t frame[512 * 448 * 4], work[32 * 32 * 4];
        PcMovieBox b = { 20, 20, 52, 52 };

        frame[(30 * 512 + 30) * 4] = 255;
        pc_movie_sub_blur(frame, 512, 448, b, work);
        assert(frame[(30 * 512 + 30) * 4] > 0);
        assert(frame[(29 * 512 + 29) * 4] > 0);
        assert(frame[(20 * 512 + 20) * 4] == 0);
    }
}

static uint8_t image[512 * 448 * 4];

static void draw(int frame, int active)
{
    memset(image, 200, sizeof(image));
    pc_movie_subs_draw(frame, image, 512, 448);
    assert(image[(350 * 512 + 256) * 4] == (active ? 110 : 200));
    assert(image[(337 * 512 + 256) * 4] == 200);
    assert(image[(350 * 512 + 256) * 4 + 3] == 200);
}

int main(int argc, char **argv)
{
    test_math();
    assert(!pc_movie_subs_start("OTHER"));
    if (argc > 1) {
        assert(!pc_movie_subs_start("1003b2"));
        draw(2, 0);
        return 0;
    }
    assert(pc_movie_subs_start("1003b2"));
    draw(1, 0);
    draw(2, 1);
    assert(image[(350 * 512 + 98) * 4] == 110 && image[(350 * 512 + 97) * 4] == 200);
    assert(image[(353 * 512 + 256) * 4] == 255 && image[(379 * 512 + 256) * 4] == 255);
    assert(image[(352 * 512 + 256) * 4] == 0 && image[(353 * 512 + 255) * 4] == 0);
    draw(4, 1);
    draw(5, 0);
    draw(6, 0);
    draw(9, 1);
    draw(10, 0);
    assert(pc_movie_subs_start("1003B2"));  /* replay resets the cursor */
    draw(0, 0);
    draw(2, 1);
    assert(!pc_movie_subs_start(NULL));     /* e.g. a logo */
    draw(2, 0);
    return 0;
}
"""


def main():
    with tempfile.TemporaryDirectory(prefix='pc-test-movie-subs-') as tmp:
        tmp = Path(tmp)
        src, exe, manifest = tmp / 'test.c', tmp / 'test', tmp / 'movies.json'
        src.write_text(HARNESS)
        subprocess.run(['gcc', '-O2', '-D_GNU_SOURCE', '-I', str(PC / 'include'),
                        '-I', str(PC / 'src'), str(src), str(PC / 'src/pc_movie_subs.c'),
                        str(PC / 'src/pc_lang_json.c'), '-o', str(exe)], check=True)
        env = dict(os.environ, XENO_PC_LANG_PACK=str(tmp), XENO_PC_LANG_LOG='1')
        disabled = dict(env)
        del disabled['XENO_PC_LANG_PACK']

        def run(*args, env=env):
            return subprocess.run([exe, *args], env=env, check=True, text=True, capture_output=True).stderr

        assert not run('off', env=disabled) and not run('missing')
        for raw in ('{"format": "a2t-movie-subs"}', '{} trailing', '{"movies": ['):
            manifest.write_text(raw)
            assert 'invalid movies.json' in run('bad')
        first = dict(start=2, end=5, box=[118, 338, 394, 396], data=b'f#3c\nB'.hex(), text='fü\nB')
        second = dict(first, start=9, end=10, data='4e', text='N')
        invalid = [dict(first, **override) for override in (
            {'start': -1}, {'end': 2}, {'end': 4294967296}, {'start': 2.5},
            {'box': [118, 338, 513, 396]}, {'box': [118, 338, 394, 396, 0]},
            {'box': [118, 396, 394, 338]}, {'data': '0'}, {'data': 'zz'},
            {'data': '660042'}, {'data': '6623'}, {'data': 'a1'}, {'data': '1761646472657373'},
        )]
        pack = dict(format='a2t-movie-subs', version=1, fps='30000/1001',
                    movies={'1003B2': [second, first, *invalid]})
        for override in ({'version': 2}, {'fps': '30'}, {'movies': []}):
            manifest.write_text(json.dumps(dict(pack, **override)))
            assert 'invalid movies.json' in run('bad')
        manifest.write_text(json.dumps(pack))
        logs = run()
        assert logs.count(f'2 subtitle lines loaded, {len(invalid)} invalid') == 1, logs
        assert logs.count('1003B2 frame 2 [2,5) fü') == 2, logs
        assert logs.count('1003B2 frame 9 [9,10) N') == 1, logs
        assert len(logs.split('1003B2 frame ')) == 4, logs
        print('Movie subtitles test passed')


if __name__ == '__main__':
    main()
