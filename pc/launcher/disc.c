/*
 * The launcher's disc image reader: plain ISO 9660 (both layers of the
 * dual-layer disc) plus the game's own archive directories (XENOSAGA.n0, as
 * xglCdGetFilePosSub in src/main/xgl_cd.c reads them). The same logic as
 * pc/tools/pss2mp4.py and pc/tools/appimage/extract_disc.py, in C so the
 * launcher needs no Python (Windows).
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "launcher.h"

#define SECTOR 2048u

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

int disc_read(Disc *d, uint64_t offset, void *buf, size_t n)
{
    if (lp_fseek(d->f, (long long)offset, SEEK_SET) != 0)
        return -1;
    return fread(buf, 1, n, d->f) == n ? 0 : -1;
}

/* One ISO 9660 directory record. */
typedef struct Rec {
    char name[64];
    uint32_t lba, size;
    int is_dir;
} Rec;

/* Reads the directory extent at lba (layer-relative sector + base); returns the records (malloc). */
static int records(Disc *d, uint32_t base, uint32_t lba, uint32_t size, Rec **out)
{
    uint8_t *data;
    Rec *r = NULL;
    int n = 0, cap = 0;
    uint32_t pos = 0;

    *out = NULL;
    if (size > (16u << 20) || !(data = malloc(size ? size : 1)))
        return -1;
    if (disc_read(d, (uint64_t)(base + lba) * SECTOR, data, size) != 0) {
        free(data);
        return -1;
    }
    while (pos < size) {
        uint8_t len = data[pos];
        uint8_t nl;

        if (len == 0) {                 /* rest of this sector is padding */
            pos = (pos / SECTOR + 1) * SECTOR;
            continue;
        }
        if (pos + len > size || len < 34)
            break;
        nl = data[pos + 32];
        if (!(nl == 1 && (data[pos + 33] == 0 || data[pos + 33] == 1)) && 33u + nl <= len) {
            if (n == cap) {
                Rec *nr = realloc(r, (size_t)(cap = cap ? cap * 2 : 64) * sizeof(Rec));

                if (!nr)
                    break;
                r = nr;
            }
            {
                int k = 0;

                for (int i = 0; i < nl && k < 63 && data[pos + 33 + i] != ';'; i++)
                    r[n].name[k++] = (char)data[pos + 33 + i];
                r[n].name[k] = 0;
            }
            r[n].lba = le32(data + pos + 2);
            r[n].size = le32(data + pos + 10);
            r[n].is_dir = (data[pos + 25] & 2) != 0;
            n++;
        }
        pos += len;
    }
    free(data);
    *out = r;
    return n;
}

int disc_open(Disc *d, const char *path, char *err, size_t errsize)
{
    uint8_t pvd[SECTOR];
    Rec *r;
    int n, found = 0;

    memset(d, 0, sizeof(*d));
    snprintf(d->path, sizeof(d->path), "%s", path);
    if (!(d->f = fopen(path, "rb"))) {
        snprintf(err, errsize, "Cannot open this file.");
        return -1;
    }
    if (disc_read(d, 16 * SECTOR, pvd, SECTOR) != 0 || memcmp(pvd + 1, "CD001", 5) != 0) {
        snprintf(err, errsize, "This is not a disc image (.iso).");
        disc_close(d);
        return -1;
    }
    d->layers = 1;
    d->base[0] = 0;
    d->root[0] = le32(pvd + 158);
    d->root_size[0] = le32(pvd + 166);
    {   /* layer 1: its own volume descriptor at layer 0's volume size; counts from that sector - 16 */
        uint32_t vs = le32(pvd + 80);
        uint8_t p1[SECTOR];

        if (disc_read(d, (uint64_t)vs * SECTOR, p1, SECTOR) == 0 && memcmp(p1 + 1, "CD001", 5) == 0) {
            d->base[1] = vs - 16;
            d->root[1] = le32(p1 + 158);
            d->root_size[1] = le32(p1 + 166);
            d->layers = 2;
        }
    }
    n = records(d, 0, d->root[0], d->root_size[0], &r);
    for (int i = 0; i < n; i++)
        if (!r[i].is_dir && strcmp(r[i].name, "SLUS_204.69") == 0)
            found = 1;
    free(r);
    if (!found) {
        snprintf(err, errsize, "This is not Xenosaga Episode I (USA, SLUS-20469).");
        disc_close(d);
        return -1;
    }
    return 0;
}

void disc_close(Disc *d)
{
    if (d->f)
        fclose(d->f);
    d->f = NULL;
}

static int copy_out(Disc *d, uint32_t lba, uint32_t size, const char *dest)
{
    char tmp[LP_PATH + 8];
    FILE *o;
    static uint8_t buf[1 << 20];
    uint64_t at = (uint64_t)lba * SECTOR;
    uint32_t left = size;

    snprintf(tmp, sizeof(tmp), "%s.part", dest);
    if (!(o = fopen(tmp, "wb")))
        return -1;
    while (left) {
        uint32_t k = left < sizeof(buf) ? left : (uint32_t)sizeof(buf);

        if (disc_read(d, at, buf, k) != 0 || fwrite(buf, 1, k, o) != k) {
            fclose(o);
            lp_remove(tmp);
            return -1;
        }
        at += k;
        left -= k;
    }
    if (fclose(o) != 0)
        return -1;
    return lp_replace(tmp, dest);
}

static void upper(char *s)
{
    for (; *s; s++)
        *s = (char)toupper((unsigned char)*s);
}

int disc_extract_loose(Disc *d, const char *out_dir, char *err, size_t errsize)
{
    Rec *r, *s;
    int n, m, found = 0;
    char path[LP_PATH], name[64];

    if (lp_mkdirs(out_dir) != 0) {
        snprintf(err, errsize, "Cannot create %s", out_dir);
        return -1;
    }
    n = records(d, 0, d->root[0], d->root_size[0], &r);
    for (int i = 0; i < n; i++) {
        snprintf(name, sizeof(name), "%s", r[i].name);
        upper(name);
        if (r[i].is_dir && strcmp(name, "IOP") == 0) {
            snprintf(path, sizeof(path), "%s%cIOP", out_dir, LP_SEP);
            lp_mkdirs(path);
            m = records(d, 0, r[i].lba, r[i].size, &s);
            for (int j = 0; j < m; j++) {
                char sub[64];

                if (s[j].is_dir)
                    continue;
                snprintf(sub, sizeof(sub), "%s", s[j].name);
                upper(sub);
                snprintf(path, sizeof(path), "%s%cIOP%c%s", out_dir, LP_SEP, LP_SEP, sub);
                if (copy_out(d, s[j].lba, s[j].size, path) != 0)
                    goto fail;
                found++;
            }
            free(s);
        } else if (!r[i].is_dir && (strcmp(name, "SYSTEM.CNF") == 0 || strcmp(name, "SLUS_204.69") == 0 ||
                                    (strncmp(name, "OV", 2) == 0 && strlen(name) > 4 &&
                                     strcmp(name + strlen(name) - 4, ".OVL") == 0))) {
            snprintf(path, sizeof(path), "%s%c%s", out_dir, LP_SEP, name);
            if (copy_out(d, r[i].lba, r[i].size, path) != 0)
                goto fail;
            found++;
        }
    }
    free(r);
    if (found < 8) {
        snprintf(err, errsize, "Only %d game files found on the disc image.", found);
        return -1;
    }
    return 0;
fail:
    free(r);
    snprintf(err, errsize, "Could not copy the game files to %s (disk full?)", out_dir);
    return -1;
}

/* ---- the archives ---- */

typedef struct MediaList {
    DiscFile *v;
    int n, cap;
} MediaList;

static int seen(const MediaList *l, const char *name, int kind)
{
    for (int i = 0; i < l->n; i++)
        if (l->v[i].kind == kind && strcmp(l->v[i].name, name) == 0)
            return 1;
    return 0;
}

/* Adds path (archive or ISO name) when it is a movie or stream. */
static void add_media(MediaList *l, const char *path, uint64_t offset, uint32_t size)
{
    const char *base = path, *dot;
    char name[64], ext[8];
    size_t n;
    int kind;

    for (const char *p = path; *p; p++)
        if (*p == '\\' || *p == '/')
            base = p + 1;
    dot = strrchr(base, '.');
    if (!dot || strlen(dot) > 5)
        return;
    snprintf(ext, sizeof(ext), "%s", dot + 1);
    upper(ext);
    if (strcmp(ext, "PSS") == 0)
        kind = MEDIA_MOVIE;
    else if (strcmp(ext, "VDS") == 0)
        kind = MEDIA_STREAM_STEREO;
    else if (strcmp(ext, "VDM") == 0)
        kind = MEDIA_STREAM_MONO;
    else if (strcmp(ext, "IPU") == 0 && base == path)
        kind = MEDIA_MOVIE_IPU;     /* the silent logos (namco, logo_msi); movie\small\ are texture movies */
    else
        return;
    n = (size_t)(dot - base);
    if (n == 0 || n >= sizeof(name))
        return;
    memcpy(name, base, n);
    name[n] = 0;
    if (kind == MEDIA_MOVIE || kind == MEDIA_MOVIE_IPU)
        upper(name);            /* the game asks for \DATA\MOVIE\MPEG2\NAME.PSS */
    if (seen(l, name, kind) || size == 0)
        return;
    if (l->n == l->cap) {
        DiscFile *nv = realloc(l->v, (size_t)(l->cap = l->cap ? l->cap * 2 : 256) * sizeof(DiscFile));

        if (!nv)
            return;
        l->v = nv;
    }
    snprintf(l->v[l->n].name, sizeof(l->v[l->n].name), "%s", name);
    l->v[l->n].offset = offset;
    l->v[l->n].size = size;
    l->v[l->n].kind = kind;
    l->n++;
}

/* The archive directory: from byte 1, records [flags][...] until a zero
 * flags byte. flags & 0x80: a directory, [flags][levels up][name]; else a
 * file, [flags][name][lbn offset:3][stored bytes:4] (+ [size:3] when flags &
 * 0x40: packed). The record length (name included) is flags & 0x3f. */
static void walk_table(MediaList *l, const uint8_t *t, uint32_t len, uint64_t table_lba)
{
    char dirs[16][160];
    int depth = 0;
    uint32_t i = 1;

    dirs[0][0] = 0;
    while (i < len && t[i]) {
        uint8_t fl = t[i];
        uint32_t ln = fl & 0x3F;

        if (ln < 1 || i + ln > len)
            break;
        if (fl & 0x80) {
            if (i + 2 > len)
                break;
            depth -= t[i + 1];
            if (depth < 0)
                depth = 0;
            if (depth + 1 < 16) {
                int k = snprintf(dirs[depth + 1], sizeof(dirs[0]), "%s", dirs[depth]);
                for (uint32_t j = i + 2; j < i + ln && k < (int)sizeof(dirs[0]) - 2; j++)
                    dirs[depth + 1][k++] = (char)t[j];
                dirs[depth + 1][k++] = '\\';
                dirs[depth + 1][k] = 0;
                depth++;
            }
            i += ln;
        } else {
            char path[256];
            const uint8_t *r;
            int k;

            if (i + ln + 7 > len)
                break;
            k = snprintf(path, sizeof(path), "%s", dirs[depth]);
            for (uint32_t j = i + 1; j < i + ln && k < (int)sizeof(path) - 1; j++)
                path[k++] = (char)t[j];
            path[k] = 0;
            r = t + i + ln;
            if (!(fl & 0x40)) {     /* packed files are never movies or streams */
                uint32_t off = r[0] | r[1] << 8 | r[2] << 16;

                add_media(l, path, (table_lba + off) * SECTOR, le32(r + 3));
            }
            i += ln + 7 + ((fl & 0x40) ? 3 : 0);
        }
    }
}

int disc_media(Disc *d, DiscFile **out)
{
    MediaList l = { 0 };

    for (int layer = 0; layer < d->layers; layer++) {
        Rec *r;
        int n = records(d, d->base[layer], d->root[layer], d->root_size[layer], &r);

        for (int i = 0; i < n; i++) {
            char up[64];
            size_t ul;
            uint8_t *t;

            snprintf(up, sizeof(up), "%s", r[i].name);
            upper(up);
            ul = strlen(up);
            if (r[i].is_dir || strncmp(up, "XENOSAGA.", 9) != 0 || up[ul - 1] != '0' || r[i].size > (8u << 20))
                continue;
            if (!(t = malloc(r[i].size)))
                continue;
            if (disc_read(d, (uint64_t)(d->base[layer] + r[i].lba) * SECTOR, t, r[i].size) == 0)
                walk_table(&l, t, r[i].size, d->base[layer] + r[i].lba);
            free(t);
        }
        free(r);
    }
    /* loose files too (a depth-limited walk of each layer) */
    for (int layer = 0; layer < d->layers; layer++) {
        struct { uint32_t lba, size; int depth; } stack[256];
        int sp = 0;

        stack[sp].lba = d->root[layer];
        stack[sp].size = d->root_size[layer];
        stack[sp++].depth = 0;
        while (sp > 0) {
            Rec *r;
            int n;

            sp--;
            n = records(d, d->base[layer], stack[sp].lba, stack[sp].size, &r);
            {
                int depth = stack[sp].depth;

                for (int i = 0; i < n; i++) {
                    if (r[i].is_dir) {
                        if (depth < 8 && sp < 255) {
                            stack[sp].lba = r[i].lba;
                            stack[sp].size = r[i].size;
                            stack[sp++].depth = depth + 1;
                        }
                    } else {
                        add_media(&l, r[i].name, (uint64_t)(d->base[layer] + r[i].lba) * SECTOR, r[i].size);
                    }
                }
            }
            free(r);
        }
    }
    *out = l.v;
    return l.n;
}
