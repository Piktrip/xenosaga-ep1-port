/*
 * PC port: controller (libpad) and memory card (libmc).
 *
 * Step-2 stubs: one DualShock 2 in port 0 with no buttons pressed, and no
 * memory card inserted. Step 3 feeds SDL input into scePadRead and backs the
 * memory card with host save files.
 */
#include "pc_platform.h"

int scePadInit(int mode) { (void)mode; PC_STUB("pad"); return 1; }
int scePadPortOpen(int port, int slot, unsigned char *dma_buffer) { (void)port; (void)slot; (void)dma_buffer; PC_STUB("pad"); return 1; }
int scePadGetState(int port, int slot) { (void)port; (void)slot; return 6; /* scePadStateStable */ }
int scePadGetReqState(int port, int slot) { (void)port; (void)slot; return 0; /* scePadReqStateComplete */ }
int scePadInfoMode(int port, int slot, int term, int offset) { (void)port; (void)slot; (void)term; (void)offset; return 7; /* DualShock */ }
int scePadInfoAct(int port, int slot, int actuator, int term) { (void)port; (void)slot; (void)actuator; (void)term; return 0; }
int scePadInfoPressMode(int port, int slot) { (void)port; (void)slot; return 1; }
int scePadEnterPressMode(int port, int slot) { (void)port; (void)slot; return 1; }
int scePadSetMainMode(int port, int slot, int mode, int lock) { (void)port; (void)slot; (void)mode; (void)lock; return 1; }
int scePadSetActAlign(int port, int slot, unsigned char *align) { (void)port; (void)slot; (void)align; return 1; }
int scePadSetActDirect(int port, int slot, unsigned char *act) { (void)port; (void)slot; (void)act; return 1; }

uint16_t pc_pad_buttons(void);
void pc_pad_sticks(uint8_t out[4]);

int scePadRead(int port, int slot, unsigned char *packet)
{
    uint16_t b = pc_pad_buttons();
    /* pressure bytes in DualShock 2 order: right left up down triangle circle cross square L1 R1 L2 R2 */
    static const uint16_t pressure_bit[12] = { 0x0020, 0x0080, 0x0010, 0x0040, 0x1000, 0x2000,
                                              0x4000, 0x8000, 0x0400, 0x0800, 0x0100, 0x0200 };
    int i;

    (void)slot;
    memset(packet, 0, 32);
    if (port != 0)
        return 0;
    packet[1] = 0x79;                       /* DualShock 2, analog + pressure */
    packet[2] = (unsigned char)~(b & 0xFF); /* buttons are active-low */
    packet[3] = (unsigned char)~(b >> 8);
    pc_pad_sticks(packet + 4);
    for (i = 0; i < 12; i++)
        packet[8 + i] = (b & pressure_bit[i]) ? 0xFF : 0;
    return 32;
}

/*
 * Memory card (libmc): slot 1 (port 0) holds a formatted 8 MB card backed by a
 * host directory, XENO_SAVE_DIR (default $XDG_DATA_HOME or ~/.local/share,
 * then xenosaga-pc/memcard0); slot 2 is empty. Every call finishes at once and
 * leaves its result for sceMcSync, as libmc's asynchronous calls do.
 */
#include <dirent.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int mc_pending, mc_cmd, mc_result;
extern int pc_mc_autosave_on;
const char *pc_autosave_root(void);

static int mc_done(int cmd, int result)
{
    mc_pending = 1;
    mc_cmd = cmd;
    mc_result = result;
    return 0;
}

static const char *mc_root(void)
{
    static char root[1024];

    if (!root[0]) {
        const char *d = getenv("XENO_SAVE_DIR"), *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
        char tmp[1024];

        if (d && *d)
            snprintf(root, sizeof(root), "%s", d);
        else if (x && *x)
            snprintf(root, sizeof(root), "%s/xenosaga-pc/memcard0", x);
        else
            snprintf(root, sizeof(root), "%s/.local/share/xenosaga-pc/memcard0", h ? h : ".");
        /* mkdir -p */
        snprintf(tmp, sizeof(tmp), "%s", root);
        for (char *p = tmp + 1; *p; p++)
            if (*p == '/') {
                *p = 0;
                mkdir(tmp, 0755);
                *p = '/';
            }
        mkdir(tmp, 0755);
        pc_log("memory card 1: %s", root);
    }
    return root;
}

const char *pc_mc_root(void) { return mc_root(); }

/* Event Theatre (pc_theatre.c): when a save slot's data file is written, its
 * scene list is written next to it. */
void pc_theatre_saved(const char *slot);
static int mc_save_fd = -1;
static char mc_save_slot[32];

static void mc_path(const char *name, char *out, size_t n)
{
    while (*name == '/')
        name++;
    /* Autosaves (pc_modern.c): while the load menu's "Autosaves" device is
     * chosen, memory card 1 reads the autosave folder instead. */
    snprintf(out, n, "%s/%s", pc_mc_autosave_on ? pc_autosave_root() : mc_root(), name);
}

void sceMcInit(void) { mc_root(); }

int sceMcGetInfo(int port, int slot, int *type, int *free, int *format)
{
    (void)slot;
    if (port != 0) {
        if (type) *type = 0;
        if (free) *free = 0;
        if (format) *format = 0;
        return mc_done(1, -10);
    }
    if (type) *type = 2;            /* sceMcTypePS2 */
    if (free) *free = 8000;         /* KB clusters free */
    if (format) *format = 1;
    return mc_done(1, 0);
}

int sceMcSync(int mode, int *command, int *result)
{
    (void)mode;
    if (!mc_pending)
        return -1;                  /* sceMcExecIdle: nothing registered */
    mc_pending = 0;
    if (command) *command = mc_cmd;
    if (result) *result = mc_result;
    return 1;                       /* sceMcExecFinish */
}

int sceMcOpen(int port, int slot, const char *name, int mode)
{
    char path[1100];
    int flags = 0, fd;

    (void)slot;
    if (port != 0)
        return mc_done(2, -10);
    mc_path(name, path, sizeof(path));
    switch (mode & 3) {
    case 2: flags = O_WRONLY; break;
    case 3: flags = O_RDWR; break;
    default: flags = O_RDONLY; break;
    }
    if (mode & 0x200)
        flags |= O_CREAT;
    fd = open(path, flags, 0644);
    {   /* "BASLUS-20469XenoNN/BASLUS-20469XenoNN" opened for writing */
        const char *n = name, *slash;

        while (*n == '/')
            n++;
        slash = strchr(n, '/');
        if (fd >= 0 && (mode & 2) && slash && (size_t)(slash - n) < sizeof(mc_save_slot)
                && !strncmp(n, "BASLUS-20469Xeno", 16)
                && !strncmp(slash + 1, n, slash - n) && slash[1 + (slash - n)] == 0) {
            mc_save_fd = fd;
            memcpy(mc_save_slot, n, slash - n);
            mc_save_slot[slash - n] = 0;
        }
    }
    if (pc_trace)
        pc_log("sceMcOpen(%s, 0x%x) = %d", path, mode, fd);
    return mc_done(2, fd < 0 ? -4 : fd);
}

int sceMcClose(int fd)
{
    close(fd);
    if (fd == mc_save_fd) {
        mc_save_fd = -1;
        pc_theatre_saved(mc_save_slot);
    }
    return mc_done(3, 0);
}
int sceMcSeek(int fd, int offset, int whence) { return mc_done(4, (int)lseek(fd, offset, whence)); }
int sceMcRead(int fd, void *buffer, int size) { return mc_done(5, (int)read(fd, buffer, size)); }
int sceMcWrite(int fd, const void *buffer, int size) { return mc_done(6, (int)write(fd, buffer, size)); }
int sceMcFlush(int fd) { fsync(fd); return mc_done(10, 0); }

int sceMcMkdir(int port, int slot, const char *name)
{
    char path[1100];

    (void)slot;
    if (port != 0)
        return mc_done(11, -10);
    mc_path(name, path, sizeof(path));
    if (mkdir(path, 0755) == 0)
        return mc_done(11, 0);
    return mc_done(11, errno == EEXIST ? -4 : -5);
}

int sceMcDelete(int port, int slot, const char *name)
{
    char path[1100];

    (void)slot;
    if (port != 0)
        return mc_done(15, -10);
    mc_path(name, path, sizeof(path));
    if (unlink(path) == 0 || rmdir(path) == 0)
        return mc_done(15, 0);
    return mc_done(15, -4);
}

/* sceMcTblGetDir: 64-byte entries (create/modify dates, size, attr, name). */
static void mc_date(unsigned char *d, time_t t)
{
    struct tm tm;

    gmtime_r(&t, &tm);
    d[0] = 0;
    d[1] = tm.tm_sec;
    d[2] = tm.tm_min;
    d[3] = tm.tm_hour;
    d[4] = tm.tm_mday;
    d[5] = tm.tm_mon + 1;
    d[6] = (tm.tm_year + 1900) & 0xff;
    d[7] = (tm.tm_year + 1900) >> 8;
}

int sceMcGetDir(int port, int slot, const char *name, int mode, int max, void *table)
{
    char dirpart[512], pattern[256], path[1100];
    const char *slash;
    unsigned char *out = table;
    DIR *d;
    struct dirent *e;
    int n = 0;

    (void)slot;
    if (port != 0)
        return mc_done(13, -10);
    if (mode != 0)                  /* continuation calls: everything came back the first time */
        return mc_done(13, 0);
    slash = strrchr(name, '/');
    if (slash) {
        snprintf(dirpart, sizeof(dirpart), "%.*s", (int)(slash - name), name);
        snprintf(pattern, sizeof(pattern), "%s", slash + 1);
    } else {
        dirpart[0] = 0;
        snprintf(pattern, sizeof(pattern), "%s", name);
    }
    mc_path(dirpart, path, sizeof(path));
    d = opendir(path);
    if (!d)
        return mc_done(13, 0);
    while ((e = readdir(d)) != NULL && n < max) {
        char full[1400];
        struct stat st;
        unsigned char *ent = out + n * 64;

        if (e->d_name[0] == '.' && strcmp(pattern, "*") != 0 && fnmatch(pattern, e->d_name, 0) != 0)
            continue;
        if (fnmatch(pattern, e->d_name, 0) != 0)
            continue;
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        if (stat(full, &st) != 0)
            continue;
        memset(ent, 0, 64);
        mc_date(ent + 0, st.st_ctime);
        mc_date(ent + 8, st.st_mtime);
        *(uint32_t *)(ent + 0x10) = S_ISDIR(st.st_mode) ? 0 : (uint32_t)st.st_size;
        *(uint16_t *)(ent + 0x14) = S_ISDIR(st.st_mode) ? 0x8427 : 0x8497;
        snprintf((char *)ent + 0x20, 32, "%s", e->d_name);
        n++;
    }
    closedir(d);
    return mc_done(13, n);
}

int sceMcFormat(int port, int slot) { (void)slot; return mc_done(16, port == 0 ? 0 : -10); }
int sceMcUnformat(int port, int slot) { (void)slot; return mc_done(17, port == 0 ? 0 : -10); }
