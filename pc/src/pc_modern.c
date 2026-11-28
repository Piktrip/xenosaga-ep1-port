/*
 * Host side of the PC-only conveniences (xmod/main/system_extras.c):
 *
 *  - the autosave store: a folder next to memory card 1's folder that holds
 *    up to 10 save folders in the memory card's own layout
 *    (BASLUS-20469XenoNN/BASLUS-20469XenoNN + icons), newest as Xeno00. The
 *    load menu's "Autosaves" device points memory card 1 at it
 *    (pc_mc_autosave_on, pc_input_mc.c), so the game's own load code reads
 *    them. PS2 saves are never touched.
 *  - the title screen's Mod Options defaults (mod-options.dat in the same
 *    parent folder).
 *
 * XENO_AUTOSAVE_DIR overrides the autosave folder.
 */
#include "pc_platform.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define AUTOSAVE_KEEP 10
#define SLOT_BASE "BASLUS-20469Xeno"

int pc_mc_autosave_on;

static void mkdir_p(const char *dir)
{
    char tmp[1024];

    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    mkdir(tmp, 0755);
}

/* The folder that holds memory card 1's folder (same rules as mc_root). */
static const char *base_dir(void)
{
    static char base[1024];

    if (!base[0]) {
        const char *d = getenv("XENO_SAVE_DIR"), *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
        char *slash;

        if (d && *d) {
            snprintf(base, sizeof(base), "%s", d);
            while (strlen(base) > 1 && base[strlen(base) - 1] == '/')
                base[strlen(base) - 1] = 0;
            slash = strrchr(base, '/');
            if (slash && slash != base)
                *slash = 0;
            else if (slash)
                slash[1] = 0;
            else
                snprintf(base, sizeof(base), ".");
        } else if (x && *x) {
            snprintf(base, sizeof(base), "%s/xenosaga-pc", x);
        } else {
            snprintf(base, sizeof(base), "%s/.local/share/xenosaga-pc", h ? h : ".");
        }
    }
    return base;
}

const char *pc_autosave_root(void)
{
    static char root[1100];

    if (!root[0]) {
        const char *a = getenv("XENO_AUTOSAVE_DIR");

        if (a && *a)
            snprintf(root, sizeof(root), "%s", a);
        else
            snprintf(root, sizeof(root), "%s/autosave", base_dir());
        mkdir_p(root);
        pc_log("autosaves: %s", root);
    }
    return root;
}

void pc_mc_set_autosave(int on)
{
    if (on != pc_mc_autosave_on && on)
        pc_autosave_root();
    pc_mc_autosave_on = on;
}

static void slot_dir(const char *root, int i, char *out, size_t n)
{
    snprintf(out, n, "%s/" SLOT_BASE "%02d", root, i);
}

static void remove_slot(const char *root, int i)
{
    char dir[1200], path[1400];
    DIR *d;
    struct dirent *e;

    slot_dir(root, i, dir, sizeof(dir));
    d = opendir(dir);
    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        unlink(path);
    }
    closedir(d);
    rmdir(dir);
}

/* Renames slot i to i + 1, data file included (it carries the folder name). */
static void move_slot(const char *root, int i)
{
    char from[1200], to[1200], a[1400], b[1400];

    slot_dir(root, i, from, sizeof(from));
    slot_dir(root, i + 1, to, sizeof(to));
    snprintf(a, sizeof(a), "%s/" SLOT_BASE "%02d", from, i);
    snprintf(b, sizeof(b), "%s/" SLOT_BASE "%02d", from, i + 1);
    rename(a, b);
    rename(from, to);
}

static int copy_file(const char *from, const char *to)
{
    char buf[4096];
    FILE *in = fopen(from, "rb"), *out;
    size_t n;

    if (!in)
        return -1;
    out = fopen(to, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
        fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
    return 0;
}

/* Copies icon.sys and xenosaga.ico from any existing save, so the folder is a
 * complete memory card save (they only matter to a PS2 browser). */
static void copy_icons(const char *dst)
{
    const char *roots[2] = { pc_autosave_root(), NULL };
    char mc[1100];
    const char *d = getenv("XENO_SAVE_DIR"), *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");

    if (d && *d)
        snprintf(mc, sizeof(mc), "%s", d);
    else if (x && *x)
        snprintf(mc, sizeof(mc), "%s/xenosaga-pc/memcard0", x);
    else
        snprintf(mc, sizeof(mc), "%s/.local/share/xenosaga-pc/memcard0", h ? h : ".");
    roots[1] = mc;
    for (int r = 0; r < 2; r++) {
        DIR *dir = opendir(roots[r]);
        struct dirent *e;

        if (!dir)
            continue;
        while ((e = readdir(dir)) != NULL) {
            char a[1400], b[1400], c[1400], t[1400];

            if (strncmp(e->d_name, SLOT_BASE, strlen(SLOT_BASE)) != 0)
                continue;
            snprintf(a, sizeof(a), "%s/%s/icon.sys", roots[r], e->d_name);
            snprintf(c, sizeof(c), "%s/%s/xenosaga.ico", roots[r], e->d_name);
            snprintf(b, sizeof(b), "%s/icon.sys", dst);
            if (strcmp(a, b) == 0)
                continue;
            if (access(a, R_OK) == 0 && access(c, R_OK) == 0) {
                copy_file(a, b);
                snprintf(t, sizeof(t), "%s/xenosaga.ico", dst);
                copy_file(c, t);
                closedir(dir);
                return;
            }
        }
        closedir(dir);
    }
}

/* Writes a new autosave (the finished SaveData image) as Xeno00, after
 * moving the older ones down and dropping the 10th. Returns 0 on success. */
int pc_autosave_write(const void *data, int size)
{
    const char *root = pc_autosave_root();
    char dir[1200], path[1400];
    FILE *f;

    remove_slot(root, AUTOSAVE_KEEP - 1);
    for (int i = AUTOSAVE_KEEP - 2; i >= 0; i--)
        move_slot(root, i);
    slot_dir(root, 0, dir, sizeof(dir));
    mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/" SLOT_BASE "00", dir);
    f = fopen(path, "wb");
    if (!f) {
        pc_log("autosave: cannot write %s: %s", path, strerror(errno));
        return -1;
    }
    if (fwrite(data, 1, (size_t)size, f) != (size_t)size) {
        fclose(f);
        pc_log("autosave: short write to %s", path);
        return -1;
    }
    fclose(f);
    copy_icons(dir);
    pc_log("autosave written: %s", path);
    return 0;
}

/* XENO_MOD_OPTIONS names the Mod Options defaults file (the trilogy launcher
 * gives each game its own, since both games keep their data in one folder). */
static void mod_options_path(char *path, size_t n)
{
    const char *e = getenv("XENO_MOD_OPTIONS");

    if (e && *e)
        snprintf(path, n, "%s", e);
    else
        snprintf(path, n, "%s/mod-options.dat", base_dir());
}

/* Title screen Mod Options defaults: n raw bytes. Returns 1 when read. */
int pc_mod_defaults_load(void *opt, int n)
{
    char path[1100];
    FILE *f;
    int ok;

    mod_options_path(path, sizeof(path));
    f = fopen(path, "rb");
    if (!f)
        return 0;
    ok = fread(opt, 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    return ok;
}

void pc_mod_defaults_save(const void *opt, int n)
{
    char path[1100];
    FILE *f;

    mkdir_p(base_dir());
    mod_options_path(path, sizeof(path));
    f = fopen(path, "wb");
    if (!f)
        return;
    fwrite(opt, 1, (size_t)n, f);
    fclose(f);
}

/* XENO_PC_TEST_LOSE=1 (test tool): every battle counts as lost, so the
 * battle-lost menu can be reached headless (abort the battle with
 * SELECT+L1+R1+START). */
int pc_test_force_lose(void)
{
    static int v = -1;

    if (v < 0)
        v = getenv("XENO_PC_TEST_LOSE") && *getenv("XENO_PC_TEST_LOSE") == '1';
    return v;
}
