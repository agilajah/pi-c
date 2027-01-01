#include "str.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void sb_init(StrBuf *sb) {
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
}

void sb_reset(StrBuf *sb) {
    sb->len = 0;
    if (sb->data) sb->data[0] = '\0';
}

bool sb_reserve(StrBuf *sb, size_t add) {
    size_t need = sb->len + add + 1;
    if (need <= sb->cap) return true;
    size_t ncap = sb->cap ? sb->cap * 2 : 128;
    while (ncap < need) {
        if (ncap > (size_t)-1 / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    char *p = (char *)realloc(sb->data, ncap);
    if (!p) return false;
    sb->data = p;
    sb->cap = ncap;
    return true;
}

bool sb_putc(StrBuf *sb, char c) {
    if (!sb_reserve(sb, 1)) return false;
    sb->data[sb->len++] = c;
    sb->data[sb->len] = '\0';
    return true;
}

bool sb_putn(StrBuf *sb, const char *s, size_t n) {
    if (n == 0) {
        if (!sb->data) return sb_reserve(sb, 0) && ((sb->data[0] = '\0'), true);
        return true;
    }
    if (!sb_reserve(sb, n)) return false;
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return true;
}

bool sb_puts(StrBuf *sb, const char *s) {
    if (!s) return true;
    return sb_putn(sb, s, strlen(s));
}

bool sb_printf(StrBuf *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return false;
    }
    if (!sb_reserve(sb, (size_t)n)) {
        va_end(ap2);
        return false;
    }
    vsnprintf(sb->data + sb->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    sb->len += (size_t)n;
    return true;
}

char *sb_take(StrBuf *sb) {
    if (!sb->data) return pi_strdup("");
    char *p = sb->data;
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    return p;
}

char *pi_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n + 1);
    return p;
}

char *pi_strndup(const char *s, size_t n) {
    if (!s) return NULL;
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

bool pi_starts_with(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    size_t pl = strlen(prefix);
    return strncmp(s, prefix, pl) == 0;
}

bool pi_ends_with(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t sl = strlen(s);
    size_t xl = strlen(suffix);
    if (xl > sl) return false;
    return strcmp(s + sl - xl, suffix) == 0;
}

int pi_strcasecmp(const char *a, const char *b) {
    if (!a && !b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

bool pi_icontains(const char *haystack, const char *needle) {
    if (!haystack || !needle) return false;
    size_t nl = strlen(needle);
    if (nl == 0) return true;
    size_t hl = strlen(haystack);
    if (nl > hl) return false;
    for (size_t i = 0; i <= hl - nl; i++) {
        bool match = true;
        for (size_t j = 0; j < nl; j++) {
            if (tolower((unsigned char)haystack[i + j]) != tolower((unsigned char)needle[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

char *pi_trim_inplace(char *s) {
    if (!s) return NULL;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
    return s;
}

char *pi_path_join(const char *a, const char *b) {
    if (!a || !a[0]) return pi_strdup(b ? b : "");
    if (!b || !b[0]) return pi_strdup(a);
    size_t al = strlen(a);
    bool slash = a[al - 1] == '/';
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, a);
    if (!slash && b[0] != '/') sb_putc(&sb, '/');
    if (slash && b[0] == '/') b++;
    sb_puts(&sb, b);
    return sb_take(&sb);
}

char *pi_path_resolve(const char *cwd, const char *path) {
    if (!path || !path[0]) return pi_strdup(cwd ? cwd : ".");
    if (path[0] == '/') return pi_strdup(path);
    if (path[0] == '~' && (path[1] == '/' || path[1] == '\0')) {
        char *home = pi_home_dir();
        if (!home) return pi_strdup(path);
        char *res = (path[1] == '\0') ? home : pi_path_join(home, path + 2);
        if (path[1] != '\0') free(home);
        return res;
    }
    return pi_path_join(cwd ? cwd : ".", path);
}

bool pi_mkdir_p(const char *path) {
    if (!path || !path[0]) return false;
    char *tmp = pi_strdup(path);
    if (!tmp) return false;
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                free(tmp);
                return false;
            }
            *p = '/';
        }
    }
    bool ok = (mkdir(tmp, 0755) == 0 || errno == EEXIST);
    free(tmp);
    return ok;
}

bool pi_file_exists(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0;
}

bool pi_is_dir(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

char *pi_read_file(const char *path, size_t *out_len) {
    if (!path) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    StrBuf sb;
    sb_init(&sb);
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (!sb_putn(&sb, buf, n)) {
            fclose(f);
            sb_free(&sb);
            return NULL;
        }
    }
    bool err = ferror(f) != 0;
    fclose(f);
    if (err) {
        sb_free(&sb);
        return NULL;
    }
    if (out_len) *out_len = sb.len;
    return sb_take(&sb);
}

bool pi_write_file_atomic(const char *path, const char *data, size_t len, int mode) {
    if (!path || !path[0]) return false;
    char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        char *dir = pi_strndup(path, (size_t)(slash - path));
        if (dir) {
            pi_mkdir_p(dir);
            free(dir);
        }
    }
    StrBuf tmp_sb;
    sb_init(&tmp_sb);
    if (!sb_printf(&tmp_sb, "%s.tmp.XXXXXX", path)) {
        sb_free(&tmp_sb);
        return false;
    }
    int fd = mkstemp(tmp_sb.data);
    if (fd < 0) {
        sb_free(&tmp_sb);
        return false;
    }
    (void)fchmod(fd, (mode_t)(mode & 0777));

    size_t off = 0;
    bool ok = true;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w > 0) {
            off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            ok = false;
            break;
        }
    }
    if (ok && fsync(fd) != 0) ok = false;
    if (close(fd) != 0) ok = false;
    if (ok && rename(tmp_sb.data, path) != 0) ok = false;
    if (!ok) unlink(tmp_sb.data);
    sb_free(&tmp_sb);
    return ok;
}

bool pi_write_file(const char *path, const char *data, size_t len) {
    if (!path) return false;
    int mode = 0644;
    struct stat st;
    if (stat(path, &st) == 0) {
        mode = (int)(st.st_mode & 0777);
    }
    return pi_write_file_atomic(path, data, len, mode);
}

char *pi_get_cwd(void) {
    char buf[4096];
    if (getcwd(buf, sizeof(buf))) return pi_strdup(buf);
    return pi_strdup(".");
}

char *pi_home_dir(void) {
    const char *h = getenv("HOME");
    if (h && h[0]) return pi_strdup(h);
    return pi_strdup(".");
}

char *pi_cwd_slug(const char *cwd) {
    StrBuf sb;
    sb_init(&sb);
    const char *s = (cwd && cwd[0]) ? cwd : ".";
    if (*s == '/') s++;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '-' || c == '_') sb_putc(&sb, (char)c);
        else sb_putc(&sb, '-');
    }
    if (sb.len == 0) sb_puts(&sb, "root");
    return sb_take(&sb);
}

int64_t pi_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

char *pi_iso_timestamp(void) {
    time_t now = time(NULL);
    struct tm tm_buf;
    gmtime_r(&now, &tm_buf);
    char buf[64];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H-%M-%SZ", &tm_buf);
    return pi_strdup(buf);
}

char *pi_iso_timestamp_utc(void) {
    time_t now = time(NULL);
    struct tm tm_buf;
    gmtime_r(&now, &tm_buf);
    char buf[64];
    strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_buf);
    return pi_strdup(buf);
}

static uint64_t splitmix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

char *pi_rand_id(void) {
    static uint64_t counter = 0;
    counter++;
    uint64_t seed = ((uint64_t)time(NULL) << 20) ^
                    ((uint64_t)getpid() << 32) ^
                    (uint64_t)pi_now_ms() ^
                    (counter * 0x9e3779b97f4a7c15ULL);
    uint64_t v = splitmix64(seed);
    char buf[32];
    snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)v);
    return pi_strdup(buf);
}

bool pi_glob_match(const char *pattern, const char *text) {
    if (!pattern || !pattern[0]) return true;
    if (!text) return false;
    const char *p = pattern;
    const char *t = text;
    const char *star = NULL;
    const char *star_t = NULL;
    while (*t) {
        if (*p == '*') {
            star = ++p;
            star_t = t;
        } else if (*p == '?' || *p == *t) {
            p++;
            t++;
        } else if (star) {
            p = star;
            t = ++star_t;
        } else {
            return false;
        }
    }
    while (*p == '*') p++;
    return *p == '\0';
}

static PiPollTickFn g_poll_tick_fn = NULL;
static void *g_poll_tick_ud = NULL;

void pi_set_poll_tick(PiPollTickFn fn, void *userdata) {
    g_poll_tick_fn = fn;
    g_poll_tick_ud = userdata;
}

void pi_fire_poll_tick(void) {
    if (g_poll_tick_fn) g_poll_tick_fn(g_poll_tick_ud);
}

static const char kStdB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *pi_base64_encode(const uint8_t *data, size_t len) {
    if (!data && len > 0) return pi_strdup("");
    size_t out_cap = ((len + 2) / 3) * 4 + 1;
    char *out = (char *)malloc(out_cap);
    if (!out) return NULL;
    size_t oi = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= (uint32_t)data[i + 2];
        out[oi++] = kStdB64[(v >> 18) & 63];
        out[oi++] = kStdB64[(v >> 12) & 63];
        out[oi++] = (i + 1 < len) ? kStdB64[(v >> 6) & 63] : '=';
        out[oi++] = (i + 2 < len) ? kStdB64[v & 63] : '=';
    }
    out[oi] = '\0';
    return out;
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

uint8_t *pi_base64_decode(const char *b64, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!b64 || !b64[0]) return NULL;
    size_t slen = strlen(b64);
    size_t cap = (slen / 4 + 1) * 3 + 1;
    uint8_t *out = (uint8_t *)malloc(cap);
    if (!out) return NULL;

    size_t oi = 0;
    int vals[4];
    int n = 0;
    bool saw_pad = false;
    for (size_t i = 0; i < slen; i++) {
        unsigned char c = (unsigned char)b64[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') {
            saw_pad = true;
            vals[n++] = -2;
        } else {
            if (saw_pad) {
                free(out);
                return NULL;
            }
            int v = b64_val(c);
            if (v < 0) {
                free(out);
                return NULL;
            }
            vals[n++] = v;
        }
        if (n == 4) {
            if (vals[0] < 0 || vals[1] < 0) {
                free(out);
                return NULL;
            }
            out[oi++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
            if (vals[2] >= 0) {
                out[oi++] = (uint8_t)(((vals[1] & 0x0F) << 4) | (vals[2] >> 2));
                if (vals[3] >= 0) {
                    out[oi++] = (uint8_t)(((vals[2] & 0x03) << 6) | vals[3]);
                }
            } else if (vals[3] >= 0) {
                free(out);
                return NULL;
            }
            n = 0;
            if (saw_pad) break;
        }
    }
    if (n == 1) {
        free(out);
        return NULL;
    } else if (n == 2) {
        if (vals[0] < 0 || vals[1] < 0) { free(out); return NULL; }
        out[oi++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
    } else if (n == 3) {
        if (vals[0] < 0 || vals[1] < 0 || vals[2] < 0) { free(out); return NULL; }
        out[oi++] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
        out[oi++] = (uint8_t)(((vals[1] & 0x0F) << 4) | (vals[2] >> 2));
    }
    if (oi == 0) {
        free(out);
        return NULL;
    }
    if (out_len) *out_len = oi;
    return out;
}
