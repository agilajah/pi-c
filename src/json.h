#ifndef PI_JSON_H
#define PI_JSON_H

#include "str.h"
#include <stdbool.h>
#include <stddef.h>

typedef enum JsonType {
    JSON_NULL = 0,
    JSON_BOOL,
    JSON_NUM,
    JSON_STR,
    JSON_ARR,
    JSON_OBJ
} JsonType;

typedef struct JsonVal JsonVal;

typedef struct JsonPair {
    char *key;
    JsonVal *val;
} JsonPair;

struct JsonVal {
    JsonType type;
    bool bool_val;
    double num_val;
    char *str_val;
    size_t str_len;
    JsonVal **arr_items;
    size_t arr_len;
    size_t arr_cap;
    JsonPair *obj_pairs;
    size_t obj_len;
    size_t obj_cap;
};

JsonVal *json_parse(const char *src, char *err_buf, size_t err_cap);
void json_free(JsonVal *v);

JsonVal *json_obj_get(const JsonVal *obj, const char *key);
const char *json_get_str(const JsonVal *obj, const char *key, const char *def);
double json_get_num(const JsonVal *obj, const char *key, double def);
bool json_get_bool(const JsonVal *obj, const char *key, bool def);
size_t json_arr_len(const JsonVal *arr);
JsonVal *json_arr_get(const JsonVal *arr, size_t idx);

void json_write_escaped(StrBuf *sb, const char *s);
void json_write_escaped_n(StrBuf *sb, const char *s, size_t n);
void json_stringify(const JsonVal *v, StrBuf *out);

#endif /* PI_JSON_H */
