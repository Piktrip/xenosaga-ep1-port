#ifndef PC_MODS_H
#define PC_MODS_H

/* One folder searched for replacement files (pc_mods.c). */
typedef struct PcModDir {
    char path[512];
    int original;           /* mods/Original: a conversion of the disc's own data */
} PcModDir;

#define PC_MOD_DIRS_MAX 3

/* Fills out[] with the folders to search for <kind> ("movies", "music"), in
 * order; returns how many. override_env names a variable that, when set,
 * replaces the list with that one folder. */
int pc_mod_dirs(const char *kind, const char *override_env, PcModDir *out, int max);

#endif
