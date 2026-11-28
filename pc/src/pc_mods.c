/*
 * PC port: where replacement and converted files are looked up.
 *
 * The mods folder (XENO_PC_MODS_DIR, default "mods" in the directory the game
 * runs from) holds
 *
 *   mods/Replacements/<kind>/   files you add (edited, upscaled, remastered)
 *   mods/Original/<kind>/       the launcher's conversions of the disc's own
 *                               movies and streams (MP4 / Ogg)
 *
 * and <kind> is "movies" or "music". A file is looked up in Replacements
 * first, then in the older flat layout (mods/<kind>/), then in Original; when
 * none has it the game reads the disc. Setting the per-kind variable
 * (XENO_PC_MOVIE_DIR, XENO_PC_MUSIC_DIR) searches that one folder only.
 * XENO_PC_ORIGINAL=0 skips mods/Original (the disc's own data plays).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pc_mods.h"

int pc_mod_dirs(const char *kind, const char *override_env, PcModDir *out, int max)
{
    const char *one = override_env ? getenv(override_env) : NULL;
    const char *root = getenv("XENO_PC_MODS_DIR");
    const char *orig = getenv("XENO_PC_ORIGINAL");
    int n = 0;

    if (one && *one) {
        if (max > 0) {
            snprintf(out[0].path, sizeof(out[0].path), "%s", one);
            out[0].original = 0;
            n = 1;
        }
        return n;
    }
    if (!root || !*root)
        root = "mods";
    if (n < max) {
        snprintf(out[n].path, sizeof(out[n].path), "%s/Replacements/%s", root, kind);
        out[n++].original = 0;
    }
    if (n < max) {
        snprintf(out[n].path, sizeof(out[n].path), "%s/%s", root, kind);
        out[n++].original = 0;
    }
    if (n < max && !(orig && orig[0] == '0')) {
        snprintf(out[n].path, sizeof(out[n].path), "%s/Original/%s", root, kind);
        out[n++].original = 1;
    }
    return n;
}
