#include "json.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct JsonParser {
    const char *s;
    size_t pos;
    char *err;
    size_t err_cap;
} JsonParser;

static void set_err(JsonParser *p, const char *msg) {
    if (!p->err || p->err_cap == 0 || p->err[0] != '\0') return;
    snprintf(p->err, p->err_cap, "JSON parse error at offset %zu: %s", p->pos, msg);
}

static void skip_ws(JsonParser *p) {
    while (p->s[p->pos] == ' ' || p->s[p->pos] == '\t' ||
           p->s[p->pos] == '\r' || p->s[p->pos] == '\n') {
        p->pos++;
    }
}

static JsonVal *alloc_val(JsonType t) {
    JsonVal *v = (JsonVal *)calloc(1, sizeof(JsonVal));
    if (v) v->type = t;
    return v;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_hex4(JsonParser *p, unsigned int *out) {
    unsigned int val = 0;
    for (int i = 0; i < 4; i++) {
        int d = hex_digit(p->s[p->pos]);
        if (d < 0) {
            set_err(p, "invalid \\uXXXX escape");
            return false;
        }
        val = (val << 4) | (unsigned int)d;
        p->pos++;
    }
    *out = val;
    return true;
}

static void append_utf8(StrBuf *sb, unsigned int cp) {
    if (cp <= 0x7F) {
        sb_putc(sb, (char)cp);
    } else if (cp <= 0x7FF) {
        sb_putc(sb, (char)(0xC0 | (cp >> 6)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        sb_putc(sb, (char)(0xE0 | (cp >> 12)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        sb_putc(sb, (char)(0xF0 | (cp >> 18)));
        sb_putc(sb, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3F)));
    }
}

static char *parse_raw_string(JsonParser *p, size_t *out_len) {
    if (p->s[p->pos] != '"') {
        set_err(p, "expected '\"'");
        return NULL;
    }
    p->pos++;
    StrBuf sb;
    sb_init(&sb);
    while (p->s[p->pos] != '\0') {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == '"') {
            if (out_len) *out_len = sb.len;
            return sb_take(&sb);
        }
        if (c == '\\') {
            char e = p->s[p->pos++];
            switch (e) {
                case '"':  sb_putc(&sb, '"'); break;
                case '\\': sb_putc(&sb, '\\'); break;
                case '/':  sb_putc(&sb, '/'); break;
                case 'b':  sb_putc(&sb, '\b'); break;
                case 'f':  sb_putc(&sb, '\f'); break;
                case 'n':  sb_putc(&sb, '\n'); break;
                case 'r':  sb_putc(&sb, '\r'); break;
                case 't':  sb_putc(&sb, '\t'); break;
                case 'u': {
                    unsigned int cp = 0;
                    if (!parse_hex4(p, &cp)) { sb_free(&sb); return NULL; }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (p->s[p->pos] == '\\' && p->s[p->pos + 1] == 'u') {
                            p->pos += 2;
                            unsigned int low = 0;
                            if (!parse_hex4(p, &low)) { sb_free(&sb); return NULL; }
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            } else {
                                set_err(p, "invalid low surrogate");
                                sb_free(&sb);
                                return NULL;
                            }
                        } else {
                            set_err(p, "missing low surrogate");
                            sb_free(&sb);
                            return NULL;
                        }
                    }
                    append_utf8(&sb, cp);
                    break;
                }
                default:
                    set_err(p, "invalid escape sequence");
                    sb_free(&sb);
                    return NULL;
            }
        } else if (c < 0x20) {
            set_err(p, "unescaped control character in string");
            sb_free(&sb);
            return NULL;
        } else {
            sb_putc(&sb, (char)c);
        }
    }
    set_err(p, "unterminated string");
    sb_free(&sb);
    return NULL;
}

static JsonVal *parse_value(JsonParser *p, int depth);

static JsonVal *parse_array(JsonParser *p, int depth) {
    p->pos++; /* '[' */
    JsonVal *v = alloc_val(JSON_ARR);
    if (!v) return NULL;
    skip_ws(p);
    if (p->s[p->pos] == ']') {
        p->pos++;
        return v;
    }
    for (;;) {
        skip_ws(p);
        JsonVal *item = parse_value(p, depth + 1);
        if (!item) { json_free(v); return NULL; }
        if (v->arr_len == v->arr_cap) {
            size_t ncap = v->arr_cap ? v->arr_cap * 2 : 8;
            JsonVal **ni = (JsonVal **)realloc(v->arr_items, ncap * sizeof(JsonVal *));
            if (!ni) { json_free(item); json_free(v); return NULL; }
            v->arr_items = ni;
            v->arr_cap = ncap;
        }
        v->arr_items[v->arr_len++] = item;
        skip_ws(p);
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == ']') {
            p->pos++;
            return v;
        }
        set_err(p, "expected ',' or ']' in array");
        json_free(v);
        return NULL;
    }
}

static JsonVal *parse_object(JsonParser *p, int depth) {
    p->pos++; /* '{' */
    JsonVal *v = alloc_val(JSON_OBJ);
    if (!v) return NULL;
    skip_ws(p);
    if (p->s[p->pos] == '}') {
        p->pos++;
        return v;
    }
    for (;;) {
        skip_ws(p);
        char *key = parse_raw_string(p, NULL);
        if (!key) { json_free(v); return NULL; }
        skip_ws(p);
        if (p->s[p->pos] != ':') {
            free(key);
            set_err(p, "expected ':' after object key");
            json_free(v);
            return NULL;
        }
        p->pos++;
        skip_ws(p);
        JsonVal *val = parse_value(p, depth + 1);
        if (!val) {
            free(key);
            json_free(v);
            return NULL;
        }
        if (v->obj_len == v->obj_cap) {
            size_t ncap = v->obj_cap ? v->obj_cap * 2 : 8;
            JsonPair *np = (JsonPair *)realloc(v->obj_pairs, ncap * sizeof(JsonPair));
            if (!np) { free(key); json_free(val); json_free(v); return NULL; }
            v->obj_pairs = np;
            v->obj_cap = ncap;
        }
        v->obj_pairs[v->obj_len].key = key;
        v->obj_pairs[v->obj_len].val = val;
        v->obj_len++;
        skip_ws(p);
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == '}') {
            p->pos++;
            return v;
        }
        set_err(p, "expected ',' or '}' in object");
        json_free(v);
        return NULL;
    }
}

static JsonVal *parse_number(JsonParser *p) {
    const char *start = p->s + p->pos;
    if (p->s[p->pos] == '-') p->pos++;
    if (!isdigit((unsigned char)p->s[p->pos])) {
        set_err(p, "invalid number");
        return NULL;
    }
    if (p->s[p->pos] == '0') {
        p->pos++;
    } else {
        while (isdigit((unsigned char)p->s[p->pos])) p->pos++;
    }
    if (p->s[p->pos] == '.') {
        p->pos++;
        if (!isdigit((unsigned char)p->s[p->pos])) {
            set_err(p, "invalid fraction in number");
            return NULL;
        }
        while (isdigit((unsigned char)p->s[p->pos])) p->pos++;
    }
    if (p->s[p->pos] == 'e' || p->s[p->pos] == 'E') {
        p->pos++;
        if (p->s[p->pos] == '+' || p->s[p->pos] == '-') p->pos++;
        if (!isdigit((unsigned char)p->s[p->pos])) {
            set_err(p, "invalid exponent in number");
            return NULL;
        }
        while (isdigit((unsigned char)p->s[p->pos])) p->pos++;
    }
    char *end = NULL;
    double num = strtod(start, &end);
    JsonVal *v = alloc_val(JSON_NUM);
    if (!v) return NULL;
    v->num_val = num;
    return v;
}

static JsonVal *parse_value(JsonParser *p, int depth) {
    if (depth > 128) {
        set_err(p, "nesting depth exceeded");
        return NULL;
    }
    skip_ws(p);
    char c = p->s[p->pos];
    if (c == '\0') {
        set_err(p, "unexpected end of input");
        return NULL;
    }
    if (c == '"') {
        size_t len = 0;
        char *s = parse_raw_string(p, &len);
        if (!s) return NULL;
        JsonVal *v = alloc_val(JSON_STR);
        if (!v) { free(s); return NULL; }
        v->str_val = s;
        v->str_len = len;
        return v;
    }
    if (c == '[') return parse_array(p, depth);
    if (c == '{') return parse_object(p, depth);
    if (c == 't' && strncmp(p->s + p->pos, "true", 4) == 0) {
        p->pos += 4;
        JsonVal *v = alloc_val(JSON_BOOL);
        if (v) v->bool_val = true;
        return v;
    }
    if (c == 'f' && strncmp(p->s + p->pos, "false", 5) == 0) {
        p->pos += 5;
        JsonVal *v = alloc_val(JSON_BOOL);
        if (v) v->bool_val = false;
        return v;
    }
    if (c == 'n' && strncmp(p->s + p->pos, "null", 4) == 0) {
        p->pos += 4;
        return alloc_val(JSON_NULL);
    }
    if (c == '-' || isdigit((unsigned char)c)) return parse_number(p);
    set_err(p, "unexpected token");
    return NULL;
}

JsonVal *json_parse(const char *src, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    if (!src) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "NULL JSON input");
        return NULL;
    }
    JsonParser p = { .s = src, .pos = 0, .err = err_buf, .err_cap = err_cap };
    JsonVal *v = parse_value(&p, 0);
    if (!v) return NULL;
    skip_ws(&p);
    if (p.s[p.pos] != '\0') {
        set_err(&p, "trailing characters after value");
        json_free(v);
        return NULL;
    }
    return v;
}

void json_free(JsonVal *v) {
    if (!v) return;
    if (v->type == JSON_STR) {
        free(v->str_val);
    } else if (v->type == JSON_ARR) {
        for (size_t i = 0; i < v->arr_len; i++) json_free(v->arr_items[i]);
        free(v->arr_items);
    } else if (v->type == JSON_OBJ) {
        for (size_t i = 0; i < v->obj_len; i++) {
            free(v->obj_pairs[i].key);
            json_free(v->obj_pairs[i].val);
        }
        free(v->obj_pairs);
    }
    free(v);
}

JsonVal *json_obj_get(const JsonVal *obj, const char *key) {
    if (!obj || obj->type != JSON_OBJ || !key) return NULL;
    for (size_t i = 0; i < obj->obj_len; i++) {
        if (strcmp(obj->obj_pairs[i].key, key) == 0) return obj->obj_pairs[i].val;
    }
    return NULL;
}

const char *json_get_str(const JsonVal *obj, const char *key, const char *def) {
    JsonVal *v = json_obj_get(obj, key);
    if (v && v->type == JSON_STR) return v->str_val;
    return def;
}

double json_get_num(const JsonVal *obj, const char *key, double def) {
    JsonVal *v = json_obj_get(obj, key);
    if (v && v->type == JSON_NUM) return v->num_val;
    return def;
}

bool json_get_bool(const JsonVal *obj, const char *key, bool def) {
    JsonVal *v = json_obj_get(obj, key);
    if (v && v->type == JSON_BOOL) return v->bool_val;
    return def;
}

size_t json_arr_len(const JsonVal *arr) {
    if (!arr || arr->type != JSON_ARR) return 0;
    return arr->arr_len;
}

JsonVal *json_arr_get(const JsonVal *arr, size_t idx) {
    if (!arr || arr->type != JSON_ARR || idx >= arr->arr_len) return NULL;
    return arr->arr_items[idx];
}

void json_write_escaped_n(StrBuf *sb, const char *s, size_t n) {
    sb_reserve(sb, n + 2);
    sb_putc(sb, '"');
    size_t i = 0;
    while (i < n) {
        size_t start = i;
        while (i < n) {
            unsigned char c = (unsigned char)s[i];
            if (c < 0x20 || c == '"' || c == '\\') break;
            i++;
        }
        if (i > start) sb_putn(sb, s + start, i - start);
        if (i >= n) break;
        unsigned char c = (unsigned char)s[i++];
        switch (c) {
            case '"':  sb_putn(sb, "\\\"", 2); break;
            case '\\': sb_putn(sb, "\\\\", 2); break;
            case '\b': sb_putn(sb, "\\b", 2); break;
            case '\f': sb_putn(sb, "\\f", 2); break;
            case '\n': sb_putn(sb, "\\n", 2); break;
            case '\r': sb_putn(sb, "\\r", 2); break;
            case '\t': sb_putn(sb, "\\t", 2); break;
            default:   sb_printf(sb, "\\u%04x", (unsigned int)c); break;
        }
    }
    sb_putc(sb, '"');
}

void json_write_escaped(StrBuf *sb, const char *s) {
    if (!s) {
        sb_puts(sb, "\"\"");
        return;
    }
    json_write_escaped_n(sb, s, strlen(s));
}

void json_stringify(const JsonVal *v, StrBuf *out) {
    if (!v || v->type == JSON_NULL) {
        sb_puts(out, "null");
        return;
    }
    switch (v->type) {
        case JSON_BOOL:
            sb_puts(out, v->bool_val ? "true" : "false");
            break;
        case JSON_NUM:
            sb_printf(out, "%.15g", v->num_val);
            break;
        case JSON_STR:
            json_write_escaped_n(out, v->str_val, v->str_len);
            break;
        case JSON_ARR:
            sb_putc(out, '[');
            for (size_t i = 0; i < v->arr_len; i++) {
                if (i > 0) sb_putc(out, ',');
                json_stringify(v->arr_items[i], out);
            }
            sb_putc(out, ']');
            break;
        case JSON_OBJ:
            sb_putc(out, '{');
            for (size_t i = 0; i < v->obj_len; i++) {
                if (i > 0) sb_putc(out, ',');
                json_write_escaped(out, v->obj_pairs[i].key);
                sb_putc(out, ':');
                json_stringify(v->obj_pairs[i].val, out);
            }
            sb_putc(out, '}');
            break;
        default:
            sb_puts(out, "null");
            break;
    }
}
