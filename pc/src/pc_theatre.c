/*
 * Event Theatre: replays the story's cutscenes from the title screen.
 *
 * Scenes (pc_theatre_scenes.inc, made by pc/tools/theatre_units.py and theatre_inc.py) are the
 * story's in-game cutscenes and pre-rendered movies, each on its own, in
 * story order and grouped into chapters at the forced saves. An in-game scene
 * runs its event script: playback starts the event the way New Game starts
 * event 1000, the movies inside it are skipped (they are scenes of their
 * own), and its first jump anywhere else ends it: the game loop is left and
 * the title screen reopens the theatre. A pre-rendered scene plays its movie
 * file from the title screen.
 *
 * The screen itself (pc_theatre_ui.c) is drawn natively at 16:9 and shown
 * the way full-screen movies are, over the title.
 *
 * Unlocks: every scene up to the furthest one any save has reached. The PS2
 * saves stay as they are; next to the memory card directory an
 * "event_theatre" directory holds one text file per save slot, written when
 * the game writes that slot, listing the scenes seen in that playthrough
 * ("ev1010", "mv:1006"). A save without one (a PS2 save, or one made before
 * this feature) is placed by the map script it was saved in.
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "pc_mods.h"

void pc_log(const char *fmt, ...);
const char *pc_mc_root(void);

typedef struct {
    const char *name;
    short secs;
    char kind;              /* 0 in-game, 1 pre-rendered */
    char chapter;
    short event;
    const char *movie;
    short exit_map;
} TheatreScene;

static const TheatreScene scenes[] = {
#include "pc_theatre_scenes.inc"
};
#define SCENE_COUNT ((int)(sizeof(scenes) / sizeof(scenes[0])))

/* For testing, every scene is open until the unlocks are reviewed; L1+R1+Select
 * in the theatre switches between this and the real unlocks. */
#define THEATRE_UNLOCK_ALL 1

#define SAVE_SIZE 0x163b0
#define SAVE_CHECKSUM 0x8
#define SAVE_EVENT_ID 0x10200

static unsigned char seen[SCENE_COUNT];     /* this playthrough */
static int unlocked_upto = -1;              /* highest unlocked scene index */
static int show_all = THEATRE_UNLOCK_ALL;
static int active = -1, subs_hidden, reopen = -1;
static int subs_pref = 1;                   /* the theatre's Subtitles setting */
static char *names[SCENE_COUNT];            /* mods/.../theatre/names.txt */

/* ---- scene table ---- */

int pc_theatre_count(void) { return SCENE_COUNT; }
const char *pc_theatre_title(int i) { return names[i] ? names[i] : scenes[i].name; }
int pc_theatre_secs(int i) { return scenes[i].secs; }
int pc_theatre_kind(int i) { return scenes[i].kind; }
int pc_theatre_chapter(int i) { return scenes[i].chapter; }
int pc_theatre_unlocked(int i) { return show_all || i <= unlocked_upto; }
int pc_theatre_event(int i) { return scenes[i].kind == 0 ? scenes[i].event : 0; }
const char *pc_theatre_movie(int i) { return scenes[i].movie; }
int pc_theatre_subs_pref(void) { return subs_pref; }
void pc_theatre_set_subs_pref(int on) { subs_pref = on; }
int pc_theatre_show_all(void) { return show_all; }
void pc_theatre_toggle_show_all(void) { show_all = !show_all; }

void pc_theatre_key(int i, char *out, size_t n)
{
    if (scenes[i].kind == 0)
        snprintf(out, n, "ev%d", scenes[i].event);
    else
        snprintf(out, n, "mv:%s", scenes[i].movie);
}

static int find_key(const char *key)
{
    char k[32];

    for (int i = 0; i < SCENE_COUNT; i++) {
        pc_theatre_key(i, k, sizeof(k));
        if (!strcasecmp(k, key))
            return i;
    }
    return -1;
}

/* First in-game scene that hands over to map script map_id, or -1. */
static int scene_for_map(int map_id)
{
    for (int i = 0; i < SCENE_COUNT; i++)
        if (map_id != 0 && scenes[i].exit_map == map_id)
            return i;
    return -1;
}

/* Scene names from the first mods folder with theatre/names.txt
 * ("key|Name" per line, as pc/data/theatre_names.txt lists them). */
static void load_names(void)
{
    PcModDir dirs[PC_MOD_DIRS_MAX];
    int n = pc_mod_dirs("theatre", "XENO_PC_THEATRE_DIR", dirs, PC_MOD_DIRS_MAX);

    for (int d = 0; d < n; d++) {
        char path[600], line[256];
        FILE *f;

        snprintf(path, sizeof(path), "%s/names.txt", dirs[d].path);
        f = fopen(path, "r");
        if (!f)
            continue;
        while (fgets(line, sizeof(line), f)) {
            char *bar = strchr(line, '|');
            int i;

            if (line[0] == '#' || !bar)
                continue;
            *bar = 0;
            bar[1 + strcspn(bar + 1, "\r\n")] = 0;
            i = find_key(line);
            if (i >= 0 && bar[1]) {
                free(names[i]);
                names[i] = strdup(bar + 1);
            }
        }
        fclose(f);
        pc_log("event theatre: names from %s", path);
        return;
    }
}

/* ---- the title menu word ---- */

static const unsigned char title_word[120 * 18 * 4] = {
#include "pc_theatre_word.inc"
};

/* The title menu texture (data\yajima\title_obj.xtx, loaded at xtx): its
 * 120x72 picture has four 18-pixel rows, of which the third (the PS2's HDD
 * install entry) gets "Event Theatre". */
void pc_theatre_title_word(void *xtx)
{
    memcpy((unsigned char *)xtx + 0x40 + 36 * 120 * 4, title_word, sizeof(title_word));
}

/* The title screen's display buffer base from its first run (title.c). */
int pc_theatre_title_base(int current)
{
    static int base = -1;

    if (base < 0)
        base = current;
    return base;
}

/* ---- the per-slot files ---- */

static void sidecar_dir(char *out, size_t n)
{
    char root[1024], *slash;

    snprintf(root, sizeof(root), "%s", pc_mc_root());
    slash = strrchr(root, '/');
    if (slash)
        *slash = 0;
    snprintf(out, n, "%s/event_theatre", root);
}

static void sidecar_path(const char *slot, char *out, size_t n)
{
    char dir[1100];

    sidecar_dir(dir, sizeof(dir));
    snprintf(out, n, "%s/%s.txt", dir, slot);
}

/* Furthest scene listed in a slot's file, -2 when it has no file. */
static int sidecar_furthest(const char *slot, unsigned char *mark)
{
    char path[1200], line[64];
    FILE *f;
    int best = -1;

    sidecar_path(slot, path, sizeof(path));
    f = fopen(path, "r");
    if (!f)
        return -2;
    while (fgets(line, sizeof(line), f)) {
        int i;

        line[strcspn(line, "\r\n")] = 0;
        i = find_key(line);
        if (i >= 0) {
            if (mark)
                mark[i] = 1;
            if (i > best)
                best = i;
        }
    }
    fclose(f);
    return best;
}

static int read_save(const char *slot, unsigned char *buf)
{
    char path[1200];
    FILE *f;
    int n;

    snprintf(path, sizeof(path), "%s/%s/%s", pc_mc_root(), slot, slot);
    f = fopen(path, "rb");
    if (!f)
        return 0;
    n = (int)fread(buf, 1, SAVE_SIZE, f);
    fclose(f);
    return n == SAVE_SIZE;
}

/* Furthest scene a save slot has reached (from its file, else its map). */
static int slot_furthest(const char *slot, unsigned char *mark)
{
    static unsigned char buf[SAVE_SIZE];
    int best = sidecar_furthest(slot, mark);

    if (best == -2) {
        best = -1;
        if (read_save(slot, buf)) {
            int map_id;

            memcpy(&map_id, buf + SAVE_EVENT_ID, 4);
            best = scene_for_map(map_id);
            if (mark)
                for (int i = 0; i <= best; i++)
                    mark[i] = 1;
        }
    }
    return best;
}

static int is_save_slot(const char *name)
{
    return !strncmp(name, "BASLUS-20469Xeno", 16) && strlen(name) == 18;
}

/* Recomputes what the theatre shows: every scene up to the furthest save. */
void pc_theatre_scan(void)
{
    static int names_loaded;
    DIR *d = opendir(pc_mc_root());
    struct dirent *e;

    if (!names_loaded) {
        names_loaded = 1;
        load_names();
    }
    unlocked_upto = -1;
    if (d) {
        while ((e = readdir(d)) != 0) {
            if (is_save_slot(e->d_name)) {
                int best = slot_furthest(e->d_name, 0);

                if (best > unlocked_upto)
                    unlocked_upto = best;
            }
        }
        closedir(d);
    }
    if (getenv("XENO_PC_THEATRE_ALL"))
        show_all = 1;
    pc_log("event theatre: %d of %d scenes reached%s", unlocked_upto + 1, SCENE_COUNT,
           show_all ? " (all shown)" : "");
}

/* The game wrote save slot `slot` (e.g. "BASLUS-20469Xeno03"): record this
 * playthrough's scenes next to it. */
void pc_theatre_saved(const char *slot)
{
    char dir[1100], path[1200];
    FILE *f;

    if (!is_save_slot(slot))
        return;
    sidecar_dir(dir, sizeof(dir));
    mkdir(dir, 0755);
    sidecar_path(slot, path, sizeof(path));
    f = fopen(path, "w");
    if (!f)
        return;
    for (int i = 0; i < SCENE_COUNT; i++)
        if (seen[i]) {
            char k[32];

            pc_theatre_key(i, k, sizeof(k));
            fprintf(f, "%s\n", k);
        }
    fclose(f);
}

/* Continue: `save` is the loaded save data. The slot whose file has the same
 * checksum gives this playthrough's scenes. */
void pc_theatre_loaded(const void *save)
{
    static unsigned char buf[SAVE_SIZE];
    DIR *d = opendir(pc_mc_root());
    struct dirent *e;

    memset(seen, 0, sizeof(seen));
    if (!d)
        return;
    while ((e = readdir(d)) != 0) {
        if (is_save_slot(e->d_name) && read_save(e->d_name, buf)
                && !memcmp(buf + SAVE_CHECKSUM, (const unsigned char *)save + SAVE_CHECKSUM, 8)) {
            slot_furthest(e->d_name, seen);
            break;
        }
    }
    closedir(d);
}

void pc_theatre_new_game(void)
{
    memset(seen, 0, sizeof(seen));
}

/* ---- noting scenes during normal play ---- */

static void note(int i)
{
    if (i >= 0 && active < 0)
        seen[i] = 1;
}

/* A movie is opening (pc_movie_open). Returns 1 when it should be skipped:
 * the movies inside an in-game theatre scene are scenes of their own. */
int pc_theatre_movie_opened(const char *path)
{
    const char *base = strrchr(path, '\\');
    char name[64];

    if (!strstr(path, "mpeg2"))
        return 0;                           /* a texture movie inside a scene */
    if (active >= 0)
        return scenes[active].kind == 0;
    base = base ? base + 1 : path;
    snprintf(name, sizeof(name), "%s", base);
    name[strcspn(name, ".")] = 0;
    for (int i = 0; i < SCENE_COUNT; i++)
        if (scenes[i].kind == 1 && !strcasecmp(scenes[i].movie, name))
            note(i);
    return 0;
}

/* ---- playback ---- */

static int playlist[SCENE_COUNT], playlist_n, playlist_pos = -1;

void pc_theatre_play(int i, int hide_subs)
{
    active = i;
    subs_hidden = hide_subs;
    pc_log("event theatre: playing %d (%s)%s", i, pc_theatre_title(i), hide_subs ? ", no subtitles" : "");
}

int pc_theatre_active(void) { return active >= 0; }

/* XENO_PC_NO_SUBTITLES=1 (test tool: the preview captures) hides them always */
int pc_theatre_subs_hidden(void)
{
    static int env = -1;

    if (env < 0)
        env = getenv("XENO_PC_NO_SUBTITLES") && *getenv("XENO_PC_NO_SUBTITLES") == '1';
    return env || (active >= 0 && subs_hidden);
}

/* Playback is over: the title screen reopens the theatre on this scene. */
void pc_theatre_finish(void)
{
    if (active >= 0)
        reopen = active;
    active = -1;
}

/* The player stopped playback (Select / Start): no further Play All scenes. */
void pc_theatre_stop_all(void)
{
    playlist_pos = -1;
    playlist_n = 0;
}

/* -1, or the scene the title screen should reopen the theatre on (once). */
int pc_theatre_reopen(void)
{
    int r = reopen;

    reopen = -1;
    return r;
}

/* Play All: the scenes to play, in order. */
void pc_theatre_play_all(const int *list, int n)
{
    memcpy(playlist, list, n * sizeof(int));
    playlist_n = n;
    playlist_pos = 0;
}

/* The next Play All scene to start, or -1 when there is none. */
int pc_theatre_next_auto(void)
{
    if (playlist_pos < 0 || playlist_pos >= playlist_n) {
        pc_theatre_stop_all();
        return -1;
    }
    return playlist[playlist_pos++];
}

/*
 * Every script jump (Runtime.jump_sub). Returns the destination to use, or -1
 * when an Event Theatre scene is over and the game loop should be left.
 */
int pc_theatre_jump(int destination)
{
    int d = destination & ~0xf0000;         /* RUNTIME_JUMP_FLAGS_MASK */
    int ev = (d & 0xf0000000) == 0x10000000 ? (d & 0xffff) : 0;

    if (active < 0) {
        if (ev)
            for (int i = 0; i < SCENE_COUNT; i++)
                if (scenes[i].kind == 0 && scenes[i].event == ev)
                    note(i);
        return destination;
    }
    if (ev && scenes[active].kind == 0 && ev == scenes[active].event)
        return destination;                 /* the scene's own start */
    return -1;
}

/* With subtitles hidden, a text window waiting for a button press continues
 * by itself after two seconds, since there is nothing on screen to read. */
int pc_theatre_autopress(const void *window)
{
    static const void *last;
    static int frames;

    if (!pc_theatre_subs_hidden())
        return 0;
    if (window != last) {
        last = window;
        frames = 0;
    }
    if (++frames >= 60) {
        frames = 0;
        last = 0;
        return 1;
    }
    return 0;
}
