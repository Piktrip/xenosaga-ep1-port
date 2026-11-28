/*
 * PC port: CD/DVD drive (libcdvd).
 *
 * sceCdRead reads 2048-byte sectors from the disc image named by XENO_ISO
 * when it is set (a raw ISO of the user's own disc); everything else is a
 * stand-in for a ready, idle drive; reads complete before the call returns.
 * The disc image defaults to game/disc.iso when XENO_ISO is not set.
 */
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include "pc_platform.h"

static int pc_iso_fd = -2;

static int iso_fd(void)
{
    if (pc_iso_fd == -2) {
        const char *p = pc_iso_path();

        pc_iso_fd = p ? open(p, O_RDONLY) : -1;
        if (p && pc_iso_fd < 0)
            pc_log("cannot open XENO_ISO=%s", p);
    }
    return pc_iso_fd;
}

int sceCdInit(int mode) { (void)mode; PC_STUB("cdvd"); return 1; }
int sceCdMmode(int media) { (void)media; PC_STUB("cdvd"); return 1; }
int sceCdDiskReady(int mode) { (void)mode; return 2; /* SCECdComplete */ }
int sceCdGetDiskType(void) { return 0x14; /* SCECdPS2DVD */ }
int sceCdGetError(void) { return 0; }
int sceCdStatus(void) { return 0; }
int sceCdSync(int mode) { (void)mode; return 0; }
int sceCdBreak(void) { PC_STUB("cdvd"); return 1; }
int sceCdPause(void) { PC_STUB("cdvd"); return 1; }
unsigned int sceCdGetReadPos(void) { return 0; }
int sceCdPowerOff(unsigned int *result) { PC_STUB("cdvd"); if (result) *result = 0; return 1; }
void *sceCdPOffCallback(void (*func)(void), void *old_func) { (void)func; PC_STUB("cdvd"); return old_func; }

int sceCdRead(int lbn, int sectors, void *destination, void *read_mode)
{
    int fd = iso_fd();

    (void)read_mode;
    if (fd < 0) {
        PC_STUB("cdvd");
        memset(destination, 0, (size_t)sectors * 2048);
        return 1;
    }
    {
        extern void pc_dma_quiesce(void);

        pc_dma_quiesce();       /* in-flight DMA may still read this memory */
    }
    if (pread(fd, destination, (size_t)sectors * 2048, (off_t)lbn * 2048) < 0)
        pc_log("sceCdRead(%d, %d) failed", lbn, sectors);
    return 1;
}

/*
 * ISO 9660 lookup on the image. The disc is dual layer: layer 1 has its own
 * volume descriptor right after layer 0's volume space (sector = layer 0
 * volume size), and its sector numbers count from (that sector - 16); the SDK
 * returns absolute sector numbers, so layer-1 results get that base added.
 * sceCdlFILE: lsn +0, size +4, name[16] +8, date[8] +24.
 */
static int iso_read(unsigned int lbn, void *buf, int sectors)
{
    int fd = iso_fd();

    if (fd < 0)
        return 0;
    return pread(fd, buf, (size_t)sectors * 2048, (off_t)lbn * 2048) == (ssize_t)sectors * 2048;
}

static int iso_layer_base(int layer, unsigned int *base)
{
    unsigned char pvd[2048];

    if (!iso_read(16, pvd, 1) || memcmp(pvd + 1, "CD001", 5) != 0)
        return 0;
    if (layer == 0) {
        *base = 0;
        return 1;
    } else {
        unsigned int vs = pvd[80] | pvd[81] << 8 | pvd[82] << 16 | (unsigned int)pvd[83] << 24;

        if (!iso_read(vs, pvd, 1) || memcmp(pvd + 1, "CD001", 5) != 0)
            return 0;
        *base = vs - 16;
        return 1;
    }
}

static unsigned int le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned int)p[3] << 24; }

static int iso_find(unsigned int base, const char *path, unsigned int *lsn, unsigned int *size, unsigned char *date)
{
    unsigned char sec[2048];
    unsigned int dir_lba, dir_size;
    const char *p = path;

    if (!iso_read(base + 16, sec, 1))
        return 0;
    dir_lba = le32(sec + 156 + 2);
    dir_size = le32(sec + 156 + 10);
    for (;;) {
        char comp[64];
        size_t n = 0;
        unsigned int off, found = 0;

        while (*p == '\\' || *p == '/')
            p++;
        if (!*p)
            return 0;
        while (*p && *p != '\\' && *p != '/' && n < sizeof(comp) - 1)
            comp[n++] = *p++;
        comp[n] = 0;
        for (off = 0; off < dir_size && !found; off += 2048) {
            unsigned int i = 0;

            if (!iso_read(base + dir_lba + off / 2048, sec, 1))
                return 0;
            while (i < 2048 && sec[i]) {
                unsigned int len = sec[i], nl = sec[i + 32];
                char name[64];

                memcpy(name, sec + i + 33, nl < 63 ? nl : 63);
                name[nl < 63 ? nl : 63] = 0;
                /* compare ignoring case; "FILE.EXT;1" matches "FILE.EXT;1" or "FILE.EXT" */
                if (strcasecmp(name, comp) == 0 ||
                    (strchr(name, ';') && !strchr(comp, ';') &&
                     strlen(comp) == (size_t)(strchr(name, ';') - name) &&
                     strncasecmp(name, comp, strlen(comp)) == 0)) {
                    dir_lba = le32(sec + i + 2);
                    dir_size = le32(sec + i + 10);
                    if (date)
                        memcpy(date, sec + i + 18, 7);
                    found = 1;
                    break;
                }
                i += len;
            }
        }
        if (!found)
            return 0;
        if (!*p) {
            *lsn = base + dir_lba;
            *size = dir_size;
            return 1;
        }
    }
}

int sceCdLayerSearchFile(void *file, const char *name, int layer)
{
    unsigned int base, lsn, size;
    unsigned char date[8] = { 0 };
    unsigned char *f = file;

    if (!iso_layer_base(layer, &base) || !iso_find(base, name, &lsn, &size, date)) {
        pc_log("sceCdLayerSearchFile(%s, layer %d): not found%s", name, layer,
               iso_fd() < 0 ? " (no disc image: set XENO_ISO)" : "");
        return 0;
    }
    memcpy(f + 0, &lsn, 4);
    memcpy(f + 4, &size, 4);
    if (pc_trace)
        pc_log("sceCdLayerSearchFile(%s, layer %d) -> lsn %u size %u", name, layer, lsn, size);
    return 1;
}

int sceCdReadDvdDualInfo(int *on_dual)
{
    unsigned int base;

    if (on_dual)
        *on_dual = iso_layer_base(1, &base);
    return 1;
}

int sceCdSearchFile(void *file, const char *name) { return sceCdLayerSearchFile(file, name, 0); }

/* sceCdCLOCK: status, second, minute, hour, pad, day, month, year (BCD) */
int sceCdReadClock(unsigned char *clock)
{
    time_t t = time(NULL);
    struct tm tm;

#define BCD(v) (unsigned char)((((v) / 10) << 4) | ((v) % 10))
    localtime_r(&t, &tm);
    clock[0] = 0;
    clock[1] = BCD(tm.tm_sec);
    clock[2] = BCD(tm.tm_min);
    clock[3] = BCD(tm.tm_hour);
    clock[4] = 0;
    clock[5] = BCD(tm.tm_mday);
    clock[6] = BCD(tm.tm_mon + 1);
    clock[7] = BCD(tm.tm_year % 100);
#undef BCD
    return 1;
}

/* Streaming (sceCdSt*): sequential reads from the image at a moving position. */
static unsigned int pc_st_lbn;
static int pc_st_running;

int sceCdStInit(unsigned int buffer_count, unsigned int bank_count, int buffer)
{ (void)buffer_count; (void)bank_count; (void)buffer; return 1; }
int sceCdStStart(unsigned int lbn, void *read_mode) { (void)read_mode; pc_st_lbn = lbn; pc_st_running = 1; return 1; }
int sceCdStRead(int sectors, void *buffer, int mode, int *result)
{
    (void)mode;
    if (result)
        *result = 0;
    if (!pc_st_running || !iso_read(pc_st_lbn, buffer, sectors))
        return 0;
    pc_st_lbn += sectors;
    return sectors;
}
int sceCdStSeek(int lbn) { pc_st_lbn = lbn; return 1; }
int sceCdStStat(void) { return pc_st_running ? 0x7fff : 0; }
int sceCdStStop(void) { pc_st_running = 0; return 1; }
