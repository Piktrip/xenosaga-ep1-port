/*
 * PC port: apply strings.json to the registry before the game starts.
 */
#include <sys/mman.h>
#include <unistd.h>

#include "pc_platform.h"
#include "pc_lang.h"
#include "pc_lang_json.h"

extern const struct PcLangString __start_pc_lstr[] __attribute__((weak));
extern const struct PcLangString __stop_pc_lstr[] __attribute__((weak));

static uint32_t crc32(const char *p, size_t n)
{
    uint32_t c = 0xffffffffu;
    int i;

    while (n--) {
        c ^= (unsigned char)*p++;
        for (i = 0; i < 8; i++)
            c = (c >> 1) ^ ((c & 1) ? 0xedb88320u : 0);
    }
    return c ^ 0xffffffffu;
}

/* The pack scanner treats zero-valued font command operands as data, not
 * terminators. Try ordinary C strings first, then the two renderer grammars
 * (cstr.py's _game_units). None may read past the registered object. */
static const char *font_nul(const char *ptr, size_t cap, int tag)
{
    static const unsigned char operands[32] = {
        0, 1, 1, 1, 1, 1, 3, 0, 0, 0, 0, 0, 3, 1, 5, 3,
        5, 6, 2, 2, 0, 0, 0, 7, 1, 1, 0, 1, 0, 0, 0, 0
    };
    const unsigned char *p = (const unsigned char *)ptr;
    size_t i = 0;

    while (i < cap) {
        unsigned int c = p[i], n = 1;

        if (!c)
            return ptr + i;
        if (tag) {
            n = c == 3 ? 2 : 1;
        } else if (c == 8 && cap - i > 1) {
            static const unsigned char sizes[] = { 2, 2, 3, 2, 2 };
            unsigned int k;

            n = 2;
            for (k = 0; k < sizeof(sizes); k++)
                if (p[i + 1] & (1u << k))
                    n += sizes[k];
        } else if (c == 0x15 && cap - i > 1) {
            n = 2 + p[i + 1];
        } else if (c == 0x1e && cap - i > 1 && p[i + 1] < 4) {
            n = 2;
        } else if (c < sizeof(operands)) {
            n += operands[c];
        }
        i += n;
    }
    return NULL;
}

static int original_matches(const char *p, unsigned int cap, unsigned int expected)
{
    const char *nul = memchr(p, 0, cap);
    int tag;

    if (!nul)
        return 0;
    if (crc32(p, nul - p) == expected)
        return 1;
    for (tag = 0; tag < 2; tag++) {
        const char *end = font_nul(p, cap, tag);

        if (end && end != nul && crc32(p, end - p) == expected)
            return 1;
    }
    return 0;
}

static int same(const char *a, const char *b)
{
    return a && b ? !strcmp(a, b) : a == b;
}

enum { NOT_FOUND, TOO_LONG, INVALID, PROTECTION, APPLIED };
struct Entry {
    const char *file, *sym, *func;
    unsigned char *data;
    size_t len;
    int status;
};

struct Write {
    struct Entry *entry;
    char *ptr;
    unsigned int room;
};

static int match_entry(const Json *j, struct Entry *e, struct Write **writes,
                       size_t *count, size_t *cap)
{
    const char *crc = pc_json_str(j, "source_crc32"), *hex = pc_json_str(j, "data");
    const struct PcLangString *r;
    unsigned int offset, slot, expected;
    size_t i, n;

    e->file = pc_json_str(j, "file");
    e->func = pc_json_str(j, "function");
    e->sym = pc_json_str(j, "symbol");
    e->status = INVALID;
    if (!e->file || !pc_json_nullable(j, "symbol") || !pc_json_nullable(j, "function") ||
        !pc_json_uint(j, "seg_offset", &offset) || !pc_json_uint(j, "slot", &slot) || !slot ||
        !crc || strlen(crc) != 8 || !pc_hex_number(crc, 8, &expected) ||
        !hex || (n = strlen(hex)) % 2)
        return 1;
    e->len = n / 2;
    e->data = malloc(e->len ? e->len : 1);
    if (!e->data)
        return 0;
    for (i = 0; i < e->len; i++) {
        unsigned int byte;

        if (!pc_hex_number(hex + 2 * i, 2, &byte))
            return 1;
        e->data[i] = byte;
    }
    e->status = NOT_FOUND;
    if (!__start_pc_lstr || !__stop_pc_lstr)
        return 1;
    for (r = __start_pc_lstr; r < __stop_pc_lstr; r++) {
        char *p;
        unsigned int room;

        if (strcmp(e->file, r->file) || !same(e->sym, r->sym) ||
            (!e->sym && !same(e->func, r->func)) || offset >= r->cap)
            continue;
        p = r->ptr + offset;
        if (!original_matches(p, r->cap - offset, expected))
            continue;
        room = slot < r->cap - offset ? slot : r->cap - offset;
        if (e->len >= room) {
            if (e->status == NOT_FOUND)
                e->status = TOO_LONG;
            continue;
        }
        if (*count == *cap) {
            size_t new_cap = *cap ? *cap * 2 : 128;
            struct Write *v = realloc(*writes, new_cap * sizeof(*v));

            if (!v)
                return 0;
            *writes = v;
            *cap = new_cap;
        }
        (*writes)[*count].entry = e;
        (*writes)[*count].ptr = p;
        (*writes)[(*count)++].room = room;
        e->status = PROTECTION;   /* at least one match, but none applied yet */
    }
    return 1;
}

static int writable(char *p, size_t n, long page)
{
    uintptr_t mask, start, end;

    if (page <= 0)
        return 0;
    mask = (uintptr_t)page - 1;
    start = (uintptr_t)p & ~mask;
    end = ((uintptr_t)p + n - 1) & ~mask;
    return mprotect((void *)start, end - start + page, PROT_READ | PROT_WRITE) == 0;
}

void pc_lang_init(void)
{
    const char *dir = getenv("XENO_PC_LANG_PACK"), *lang = getenv("XENO_PC_LANG");
    const char *log = getenv("XENO_PC_LANG_LOG"), *format;
    static const char *reason[] = { "not found (key or CRC)", "too long", "invalid entry", "mprotect failed" };
    static int initialized;
    char *buf;
    Json *root = NULL;
    const Json *list, *j;
    struct Entry *entries = NULL;
    struct Write *writes = NULL;
    size_t n = 0, count = 0, cap = 0, i;
    size_t totals[APPLIED + 1] = { 0 };
    long page;

    if (initialized)
        return;
    initialized = 1;
    if (!dir || !*dir)
        return;
    if (!lang || !*lang)
        lang = "pack";
    root = pc_json_read(dir, "strings.json", &buf);
    if (!buf) {
        pc_log("lang %s: cannot read %s/strings.json", lang, dir);
        return;
    }
    format = pc_json_str(root, "format");
    list = pc_json_get(root, "strings");
    if (!format || strcmp(format, "a2t-langpack") || !list || list->type != J_ARR) {
        pc_log("lang %s: invalid strings.json", lang);
        goto done;
    }
    for (j = list->child; j; j = j->next)
        n++;
    entries = calloc(n ? n : 1, sizeof(*entries));
    if (!entries)
        goto oom;
    for (i = 0, j = list->child; j; j = j->next, i++)
        if (!match_entry(j, &entries[i], &writes, &count, &cap))
            goto oom;

    /* Always match against original bytes, including for duplicate entries. */
    page = sysconf(_SC_PAGESIZE);
    for (i = 0; i < count; i++) {
        struct Write *w = &writes[i];
        struct Entry *e = w->entry;

        if (!writable(w->ptr, w->room, page))
            continue;
        memcpy(w->ptr, e->data, e->len);
        memset(w->ptr + e->len, 0, w->room - e->len);
        e->status = APPLIED;
    }
    for (i = 0; i < n; i++) {
        struct Entry *e = &entries[i];

        totals[e->status]++;
        if (e->status != APPLIED && log && !strcmp(log, "1"))
            pc_log("lang %s: %s symbol=%s function=%s: %s", lang,
                   e->file ? e->file : "-", e->sym ? e->sym : "-",
                   e->func ? e->func : "-", reason[e->status]);
    }
    pc_log("lang %s: %zu of %zu strings, %zu not found, %zu too long", lang,
           totals[APPLIED], n, totals[NOT_FOUND], totals[TOO_LONG]);
    if (totals[INVALID] || totals[PROTECTION])
        pc_log("lang %s: %zu invalid entries, %zu could not make writable",
               lang, totals[INVALID], totals[PROTECTION]);
    goto done;
oom:
    pc_log("lang %s: out of memory loading strings.json", lang);
done:
    if (entries)
        for (i = 0; i < n; i++)
            free(entries[i].data);
    free(entries);
    free(writes);
    pc_json_free(root);
    free(buf);
}
