/*
 * PC port: SDK file I/O (sceOpen and friends) and the HDD/pfs calls.
 *
 * Paths are mapped to host files: "cdrom0:\\DIR\\FILE.EXT;1" and "cdrom:..."
 * resolve under the extracted disc (XENO_GAME_DIR), "host0:"/"host:" under the
 * current directory. The HDD (pfs/hdd0) calls are stubs that report "no HDD",
 * which is what a PS2 without the network adaptor reports.
 */
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "pc_platform.h"

#define SCE_RDONLY 0x0001
#define SCE_WRONLY 0x0002
#define SCE_RDWR 0x0003
#define SCE_APPEND 0x0100
#define SCE_CREAT 0x0200
#define SCE_TRUNC 0x0400

/* Case-insensitive lookup of one path component in dir (the disc is upper case). */
static int find_ci(const char *dir, const char *name, char *out, size_t outsz)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    if (!d)
        return 0;
    while ((e = readdir(d)) != NULL) {
        if (strcasecmp(e->d_name, name) == 0) {
            snprintf(out, outsz, "%.700s/%.255s", dir, e->d_name);
            closedir(d);
            return 1;
        }
    }
    closedir(d);
    return 0;
}

static void map_path(const char *ps2, char *out, size_t outsz)
{
    const char *rest = ps2;
    const char *root = ".";
    char comp[256], cur[1024];
    const char *p;

    if (strncmp(ps2, "cdrom", 5) == 0) {
        root = pc_game_dir();
        rest = strchr(ps2, ':') ? strchr(ps2, ':') + 1 : ps2;
    } else if (strncmp(ps2, "host", 4) == 0) {
        rest = strchr(ps2, ':') ? strchr(ps2, ':') + 1 : ps2;
    }
    snprintf(cur, sizeof(cur), "%s", root);
    p = rest;
    while (*p) {
        size_t n = 0;

        while (*p == '\\' || *p == '/')
            p++;
        while (*p && *p != '\\' && *p != '/' && *p != ';' && n < sizeof(comp) - 1)
            comp[n++] = *p++;
        comp[n] = 0;
        if (*p == ';')
            while (*p && *p != '\\' && *p != '/')
                p++;
        if (n == 0)
            continue;
        {
            char next[1024];

            if (!find_ci(cur, comp, next, sizeof(next)))
                snprintf(next, sizeof(next), "%.700s/%.255s", cur, comp);
            memcpy(cur, next, sizeof(cur));
        }
    }
    snprintf(out, outsz, "%s", cur);
}

int sceOpen(const char *path, int flags, ...)
{
    char host[1024];
    int oflags = 0, fd;

    map_path(path, host, sizeof(host));
    switch (flags & 3) {
    case SCE_WRONLY: oflags = O_WRONLY; break;
    case SCE_RDWR: oflags = O_RDWR; break;
    default: oflags = O_RDONLY; break;
    }
    if (flags & SCE_APPEND) oflags |= O_APPEND;
    if (flags & SCE_CREAT) oflags |= O_CREAT;
    if (flags & SCE_TRUNC) oflags |= O_TRUNC;
    fd = open(host, oflags, 0644);
    if (pc_trace || fd < 0)
        pc_log("sceOpen(%s) -> %s = %d", path, host, fd);
    return fd < 0 ? -1 : fd;
}

int sceClose(int fd) { return close(fd); }
int sceRead(int fd, void *buffer, int size) { return (int)read(fd, buffer, size); }
int sceWrite(int fd, const void *buffer, int size) { return (int)write(fd, buffer, size); }
int sceLseek(int fd, int offset, int whence) { return (int)lseek(fd, offset, whence); }
int sceRemove(const char *path) { char h[1024]; map_path(path, h, sizeof(h)); return unlink(h); }
int sceMkdir(const char *path, int mode) { char h[1024]; map_path(path, h, sizeof(h)); return mkdir(h, mode ? mode : 0755); }

/* HDD (pfs/hdd0): no HDD present */
int sceDopen(const char *path) { (void)path; PC_STUB("hdd"); return -1; }
int sceDread(int fd, void *entry) { (void)fd; (void)entry; PC_STUB("hdd"); return 0; }
int sceDclose(int fd) { (void)fd; PC_STUB("hdd"); return 0; }
int sceGetstat(const char *path, void *stat) { (void)path; (void)stat; PC_STUB("hdd"); return -1; }
int sceChstat(const char *path, void *stat, unsigned int flags) { (void)path; (void)stat; (void)flags; PC_STUB("hdd"); return -1; }
int sceMount(const char *mp, const char *dev, int flags, void *arg, unsigned int len)
{ (void)mp; (void)dev; (void)flags; (void)arg; (void)len; PC_STUB("hdd"); return -1; }
int sceUmount(const char *path) { (void)path; PC_STUB("hdd"); return -1; }
int sceFormat(const char *dev, const char *blockdev, void *arg, int len)
{ (void)dev; (void)blockdev; (void)arg; (void)len; PC_STUB("hdd"); return -1; }
int sceDevctl(const char *dev, int cmd, const void *in, unsigned int insz, void *out, unsigned int outsz)
{ (void)dev; (void)cmd; (void)in; (void)insz; (void)out; (void)outsz; PC_STUB("hdd"); return -1; }
int sceIoctl2(int fd, int cmd, const void *in, unsigned int insz, void *out, unsigned int outsz)
{ (void)fd; (void)cmd; (void)in; (void)insz; (void)out; (void)outsz; PC_STUB("hdd"); return -1; }
int sceFsReset(void) { PC_STUB("hdd"); return 0; }
