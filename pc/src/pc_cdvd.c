/*
 * PC port: CD/DVD drive (libcdvd).
 *
 * sceCdRead reads 2048-byte sectors from the disc image named by XENO_ISO
 * when it is set (a raw ISO of the user's own disc); everything else is a
 * stand-in for a ready, idle drive; reads complete before the call returns.
 * The disc image defaults to game/disc.iso when XENO_ISO is not set.
 */
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "pc_platform.h"

#define SECTOR 2048u

/* Immutable after the first access. Each extent is either a patched archive
 * directory (memory) or a loose file (opened only when read). */
static struct Extent {
    unsigned int lba, sectors, size;
    unsigned char *table;
    char *path;
} *extents;
static size_t extent_count, extent_cap;
static int pc_iso_fd = -1;
static pthread_once_t iso_once = PTHREAD_ONCE_INIT;
static void iso_init(void);

static int iso_fd(void)
{
    pthread_once(&iso_once, iso_init);
    return pc_iso_fd;
}

/* First extent whose end is after lba. */
static size_t extent_at(unsigned int lba)
{
    size_t lo = 0, hi = extent_count;

    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;

        if (lba >= extents[mid].lba + extents[mid].sectors)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* Full-screen movies use a host file directly instead of sceCdRead. */
const char *pc_cdvd_loose_path(unsigned int lba)
{
    size_t i;

    iso_fd();
    i = extent_at(lba);
    return i < extent_count && extents[i].lba == lba ? extents[i].path : NULL;
}

static ssize_t disc_read(int fd, unsigned int lba, void *buffer, int count)
{
    unsigned char *buf = buffer;
    size_t i, total = 0;

    if (!extent_count)
        return pread(fd, buf, (size_t)count * SECTOR, (off_t)lba * SECTOR);
    i = extent_at(lba);
    while (count > 0) {
        const struct Extent *e = i < extent_count ? &extents[i] : NULL;
        unsigned int n = count;
        size_t bytes;
        ssize_t got;

        if (e && lba >= e->lba) {
            size_t pos = (size_t)(lba - e->lba) * SECTOR;

            if (n >= e->sectors - (lba - e->lba)) {
                n = e->sectors - (lba - e->lba);
                i++;
            }
            bytes = (size_t)n * SECTOR;
            if (e->table) {
                memcpy(buf, e->table + pos, bytes);
            } else {
                size_t used = e->size - pos < bytes ? e->size - pos : bytes;
                int loose = open(e->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);

                if (loose < 0)
                    return -1;
                got = pread(loose, buf, used, pos);
                close(loose);
                if (got != (ssize_t)used)
                    return -1;
                memset(buf + used, 0, bytes - used);
            }
        } else {
            if (e && n > e->lba - lba)
                n = e->lba - lba;
            bytes = (size_t)n * SECTOR;
            got = pread(fd, buf, bytes, (off_t)lba * SECTOR);
            if (got < 0)
                return -1;
            if (got != (ssize_t)bytes)
                return total + got;
        }
        count -= n;
        lba += n;
        buf += bytes;
        total += bytes;
    }
    return total;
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
    if (disc_read(fd, lbn, destination, sectors) < 0)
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
    return disc_read(fd, lbn, buf, sectors) == (ssize_t)sectors * (ssize_t)SECTOR;
}

/* During initialization, read the raw image without entering pthread_once. */
static int iso_raw(unsigned int lbn, void *buf, size_t bytes)
{
    return pread(pc_iso_fd, buf, bytes, (off_t)lbn * SECTOR) == (ssize_t)bytes;
}

static int raw_layer_base(int layer, unsigned int *base)
{
    unsigned char pvd[2048];

    if (!iso_raw(16, pvd, sizeof(pvd)) || memcmp(pvd + 1, "CD001", 5) != 0)
        return 0;
    if (layer == 0) {
        *base = 0;
        return 1;
    } else {
        unsigned int vs = pvd[80] | pvd[81] << 8 | pvd[82] << 16 | (unsigned int)pvd[83] << 24;

        if (vs < 16 || !iso_raw(vs, pvd, sizeof(pvd)) || memcmp(pvd + 1, "CD001", 5) != 0)
            return 0;
        *base = vs - 16;
        return 1;
    }
}

static int iso_layer_base(int layer, unsigned int *base)
{
    return iso_fd() >= 0 && raw_layer_base(layer, base);
}

static unsigned int le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned int)p[3] << 24; }

static unsigned int sector_count(unsigned int bytes)
{
    return bytes / SECTOR + (bytes % SECTOR != 0);
}

static int add_extent(struct Extent e)
{
    if (extent_count == extent_cap) {
        size_t cap = extent_cap ? extent_cap * 2 : 128;
        struct Extent *v = realloc(extents, cap * sizeof(*v));

        if (!v)
            return 0;
        extents = v;
        extent_cap = cap;
    }
    extents[extent_count++] = e;
    return 1;
}

static int path_component(const unsigned char *p, size_t len)
{
    return len && !(len == 1 && p[0] == '.') &&
           !(len == 2 && p[0] == '.' && p[1] == '.') &&
           !memchr(p, 0, len) && !memchr(p, '/', len) && !memchr(p, '\\', len);
}

struct LangDisc {
    const char *dir;
    unsigned int image_end, end, files;
    int verbose;
};

/* XENOSAGA.n0 records: directory names carry a count of levels to go up.
 * File offsets are relative to the table, not to the start of the layer. */
static int patch_table(struct LangDisc *lang, unsigned int lba, unsigned int size)
{
    struct Extent table = { lba, sector_count(size), size, NULL, NULL };
    unsigned char *t;
    char path[PATH_MAX];
    size_t dirs[64], depth = 0, i = 1;
    unsigned int before = lang->files;

    if (!size || lba >= lang->image_end || table.sectors > lang->image_end - lba)
        return 0;
    t = malloc((size_t)table.sectors * SECTOR);
    if (!t || !iso_raw(lba, t, (size_t)table.sectors * SECTOR))
        goto fail;
    dirs[0] = strlen(lang->dir) + 1;
    if (dirs[0] >= sizeof(path))
        goto fail;
    memcpy(path, lang->dir, dirs[0] - 1);
    path[dirs[0] - 1] = '/';
    while (i < size && t[i]) {
        unsigned int flags = t[i], len = flags & 0x3f;
        unsigned char *r;
        size_t at;

        if (len < 2 || len > size - i)
            goto fail;
        r = t + i + len;
        if (flags & 0x80) {
            depth = depth > t[i + 1] ? depth - t[i + 1] : 0;
            at = dirs[depth];
            if (depth + 1 >= sizeof(dirs) / sizeof(*dirs) ||
                at + len > sizeof(path) || !path_component(t + i + 2, len - 2))
                goto fail;
            memcpy(path + at, t + i + 2, len - 2);
            path[at + len - 2] = '/';
            dirs[++depth] = at + len - 1;
            i += len;
            continue;
        }
        i += len + (flags & 0x40 ? 10 : 7);
        if (i > size)
            goto fail;
        at = dirs[depth];
        if (!(flags & 0x40) && at + len <= sizeof(path) && path_component(r - len + 1, len - 1)) {
            struct stat st;
            unsigned int rel = r[0] | r[1] << 8 | r[2] << 16;
            unsigned int old = sector_count(le32(r + 3));
            struct Extent e = { lba + rel, 0, 0, NULL, NULL };
            int append;

            memcpy(path + at, r - len + 1, len - 1);
            path[at + len - 1] = 0;
            if (stat(path, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
                (uint64_t)st.st_size > UINT_MAX)
                continue;
            e.size = st.st_size;
            e.sectors = sector_count(e.size);
            append = e.sectors > old;
            if (append)
                e.lba = lang->end;
            if (e.lba < lba || e.lba - lba > 0xffffffu ||
                e.sectors > UINT_MAX - e.lba ||
                (!append && (e.lba > lang->image_end || e.sectors > lang->image_end - e.lba)))
                continue;
            if (e.sectors) {
                e.path = strdup(path);
                if (!e.path || !add_extent(e)) {
                    free(e.path);
                    goto fail;
                }
            }
            if (append)
                lang->end += e.sectors;
            rel = e.lba - lba;
            r[0] = rel; r[1] = rel >> 8; r[2] = rel >> 16;
            r[3] = e.size; r[4] = e.size >> 8; r[5] = e.size >> 16; r[6] = e.size >> 24;
            lang->files++;
            if (lang->verbose)
                pc_log("lang disc: %s (%s)", path + dirs[0], append ? "appended" : "in place");
        }
    }
    if (lang->files != before) {
        table.table = t;
        if (!add_extent(table))
            goto fail;
    } else {
        free(t);
    }
    return 1;
fail:
    free(t);
    return 0;
}

static int patch_layer(struct LangDisc *lang, unsigned int base)
{
    unsigned char sec[SECTOR];
    unsigned int root, left;

    if (!iso_raw(base + 16, sec, sizeof(sec)))
        return 0;
    root = base + le32(sec + 158);
    left = sector_count(le32(sec + 166));
    if (root < base || root >= lang->image_end || left > lang->image_end - root)
        return 0;
    while (left--) {
        unsigned int i;

        if (!iso_raw(root++, sec, sizeof(sec)))
            return 0;
        for (i = 0; i < SECTOR && sec[i]; i += sec[i]) {
            const unsigned char *r = sec + i;
            unsigned int len = r[0], n;
            const char *name = (const char *)r + 33, *ver;
            unsigned int size, lba;

            if (len < 34 || len > SECTOR - i || r[32] > len - 33)
                return 0;
            n = r[32];
            ver = memchr(name, ';', n);
            if (ver)
                n = ver - name;
            size = le32(r + 10);
            lba = base + le32(r + 2);
            if (!(r[25] & 2) && n > 9 && name[n - 1] == '0' &&
                !strncasecmp(name, "XENOSAGA.", 9) && size <= (8u << 20) &&
                (lba < base || !patch_table(lang, lba, size)))
                return 0;
        }
    }
    return 1;
}

static int extent_order(const void *a, const void *b)
{
    unsigned int x = ((const struct Extent *)a)->lba, y = ((const struct Extent *)b)->lba;

    return (x > y) - (x < y);
}

static void iso_init(void)
{
    const char *p = pc_iso_path(), *log = getenv("XENO_PC_LANG_LOG");
    struct LangDisc lang = { getenv("XENO_PC_LANG_DIR"), 0, 0, 0, log && !strcmp(log, "1") };
    struct stat st;
    unsigned int base;
    size_t i;

    pc_iso_fd = p ? open(p, O_RDONLY | O_CLOEXEC) : -1;
    if (p && pc_iso_fd < 0)
        pc_log("cannot open XENO_ISO=%s", p);
    if (!lang.dir || !*lang.dir)
        return;
    if (pc_iso_fd < 0 || fstat(pc_iso_fd, &st) || st.st_size <= 0 ||
        (uint64_t)st.st_size > (uint64_t)UINT_MAX * SECTOR)
        goto fail;
    lang.end = lang.image_end = ((uint64_t)st.st_size + SECTOR - 1) / SECTOR;
    if (!raw_layer_base(0, &base) || !patch_layer(&lang, base) ||
        (raw_layer_base(1, &base) && !patch_layer(&lang, base)))
        goto fail;
    if (extent_count)
        qsort(extents, extent_count, sizeof(*extents), extent_order);
    for (i = 1; i < extent_count; i++)
        if (extents[i - 1].lba + extents[i - 1].sectors > extents[i].lba)
            goto fail;
    pc_log("lang disc: %u files from %s", lang.files, lang.dir);
    return;
fail:
    for (i = 0; i < extent_count; i++) {
        free(extents[i].path);
        free(extents[i].table);
    }
    free(extents);
    extents = NULL;
    extent_count = 0;
    pc_log("lang disc: 0 files from %s (could not build virtual disc)", lang.dir);
}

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
