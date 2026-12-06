#ifndef PC_LANG_JSON_H
#define PC_LANG_JSON_H

#include <stddef.h>

enum { J_NULL, J_STR, J_NUM, J_OBJ, J_ARR, J_BOOL };
typedef struct Json {
    int type;
    char *key, *str;
    size_t key_len, str_len;
    unsigned int num;
    int is_uint;
    struct Json *child, *next;
} Json;

/* Free the tree and its backing storage separately. */
Json *pc_json_read(const char *dir, const char *name, char **storage);
void pc_json_free(Json *j);
const Json *pc_json_get(const Json *j, const char *key);
const char *pc_json_str(const Json *j, const char *key);
int pc_json_nullable(const Json *j, const char *key);
int pc_json_uint(const Json *j, const char *key, unsigned int *value);
int pc_hex_number(const char *s, size_t n, unsigned int *value);

#endif
