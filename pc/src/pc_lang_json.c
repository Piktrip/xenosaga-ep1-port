/* Small language pack JSON reader. Strings are decoded into the input buffer. */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pc_lang_json.h"

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

int pc_hex_number(const char *s, size_t n, unsigned int *v)
{
    *v = 0;
    while (n--) {
        int d = hex_digit((unsigned char)*s++);

        if (d < 0)
            return 0;
        *v = (*v << 4) | d;
    }
    return 1;
}

void pc_json_free(Json *j)
{
    while (j) {
        Json *next = j->next;

        pc_json_free(j->child);
        free(j);
        j = next;
    }
}

static void json_ws(char **p)
{
    *p += strspn(*p, " \t\r\n");
}

static char *json_string(char **p, size_t *len)
{
    char *start = *p + 1, *s = start, *out = start;

    while (*s != '"') {
        unsigned int c = (unsigned char)*s++;

        if (c < 0x20)
            return NULL;
        if (c != '\\') {
            *out++ = c;
            continue;
        }
        switch (*s++) {
        case '"': c = '"'; break;
        case '\\': c = '\\'; break;
        case '/': c = '/'; break;
        case 'n': c = '\n'; break;
        case 't': c = '\t'; break;
        case 'r': c = '\r'; break;
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        case 'u':
            if (!pc_hex_number(s, 4, &c))
                return NULL;
            s += 4;
            if (c >= 0xd800 && c < 0xdc00) {
                unsigned int lo;

                if (s[0] != '\\' || s[1] != 'u' || !pc_hex_number(s + 2, 4, &lo) ||
                    lo < 0xdc00 || lo >= 0xe000)
                    return NULL;
                c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00);
                s += 6;
            } else if (c >= 0xdc00 && c < 0xe000) {
                return NULL;
            }
            if (c >= 0x10000) {
                *out++ = 0xf0 | (c >> 18);
                *out++ = 0x80 | ((c >> 12) & 63);
            } else if (c >= 0x800) {
                *out++ = 0xe0 | (c >> 12);
            }
            if (c >= 0x800)
                *out++ = 0x80 | ((c >> 6) & 63);
            else if (c >= 0x80)
                *out++ = 0xc0 | (c >> 6);
            if (c >= 0x80)
                c = 0x80 | (c & 63);
            break;
        default: return NULL;
        }
        *out++ = c;
    }
    *len = out - start;
    *out = 0;
    *p = s + 1;
    return start;
}

static int digit(int c)
{
    return c >= '0' && c <= '9';
}

static int json_number(char **p, Json *j)
{
    char *s = *p;
    int valid_uint = *s != '-';
    unsigned int v = 0;

    if (*s == '-')
        s++;
    if (*s == '0') {
        s++;
    } else {
        if (!digit(*s))
            return 0;
        do {
            unsigned int d = *s++ - '0';

            if (v > (UINT_MAX - d) / 10)
                valid_uint = 0;
            v = v * 10 + d;
        } while (digit(*s));
    }
    if (*s == '.') {
        valid_uint = 0;
        if (!digit(*++s))
            return 0;
        while (digit(*s))
            s++;
    }
    if (*s == 'e' || *s == 'E') {
        valid_uint = 0;
        s++;
        if (*s == '+' || *s == '-')
            s++;
        if (!digit(*s))
            return 0;
        while (digit(*s))
            s++;
    }
    j->num = v;
    j->is_uint = valid_uint;
    *p = s;
    return 1;
}

static Json *json_value(char **p, int depth)
{
    Json *j;

    json_ws(p);
    if (depth > 32 || !(j = calloc(1, sizeof(*j))))
        return NULL;
    if (**p == '{' || **p == '[') {
        int obj = **p == '{', close = obj ? '}' : ']';
        Json **tail = &j->child;

        j->type = obj ? J_OBJ : J_ARR;
        ++*p;
        json_ws(p);
        if (**p != close) {
            for (;;) {
                char *key = NULL;
                size_t key_len = 0;

                json_ws(p);
                if (obj) {
                    if (**p != '"' || !(key = json_string(p, &key_len)))
                        goto bad;
                    json_ws(p);
                    if (**p != ':')
                        goto bad;
                    ++*p;
                }
                if (!(*tail = json_value(p, depth + 1)))
                    goto bad;
                (*tail)->key = key;
                (*tail)->key_len = key_len;
                tail = &(*tail)->next;
                json_ws(p);
                if (**p != ',')
                    break;
                ++*p;
            }
        }
        if (**p != close)
            goto bad;
        ++*p;
    } else if (**p == '"') {
        j->type = J_STR;
        if (!(j->str = json_string(p, &j->str_len)))
            goto bad;
    } else if (!strncmp(*p, "null", 4)) {
        j->type = J_NULL;
        *p += 4;
    } else if (!strncmp(*p, "true", 4) || !strncmp(*p, "false", 5)) {
        j->type = J_BOOL;
        *p += **p == 't' ? 4 : 5;
    } else {
        j->type = J_NUM;
        if (!json_number(p, j))
            goto bad;
    }
    return j;
bad:
    pc_json_free(j);
    return NULL;
}

const Json *pc_json_get(const Json *j, const char *key)
{
    const Json *f;
    size_t n = strlen(key);

    if (!j || j->type != J_OBJ)
        return NULL;
    for (f = j->child; f; f = f->next)
        if (f->key_len == n && !memcmp(f->key, key, n))
            return f;
    return NULL;
}

const char *pc_json_str(const Json *j, const char *key)
{
    const Json *f = pc_json_get(j, key);

    return f && f->type == J_STR && !memchr(f->str, 0, f->str_len) ? f->str : NULL;
}

int pc_json_nullable(const Json *j, const char *key)
{
    const Json *f = pc_json_get(j, key);

    return f && (f->type == J_NULL || (f->type == J_STR && !memchr(f->str, 0, f->str_len)));
}

int pc_json_uint(const Json *j, const char *key, unsigned int *value)
{
    const Json *f = pc_json_get(j, key);

    if (!f || f->type != J_NUM || !f->is_uint)
        return 0;
    *value = f->num;
    return 1;
}

static char *read_file(const char *dir, const char *name)
{
    FILE *f;
    char *path, *buf = NULL;
    long n;

    if (asprintf(&path, "%s/%s", dir, name) < 0)
        return NULL;
    f = fopen(path, "rb");
    free(path);
    if (!f)
        return NULL;
    if (!fseek(f, 0, SEEK_END) && (n = ftell(f)) >= 0 && n <= (32L << 20) &&
        !fseek(f, 0, SEEK_SET) && (buf = malloc((size_t)n + 1))) {
        if (fread(buf, 1, n, f) != (size_t)n || memchr(buf, 0, n)) {
            free(buf);
            buf = NULL;
        } else {
            buf[n] = 0;
        }
    }
    fclose(f);
    return buf;
}

Json *pc_json_read(const char *dir, const char *name, char **storage)
{
    Json *root;
    char *p;

    *storage = p = read_file(dir, name);
    if (!p)
        return NULL;
    root = json_value(&p, 0);
    json_ws(&p);
    if (*p) {
        pc_json_free(root);
        root = NULL;
    }
    return root;
}
