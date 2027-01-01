#ifndef PI_STR_H
#define PI_STR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct StrBuf {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

void sb_init(StrBuf *sb);
void sb_free(StrBuf *sb);
void sb_reset(StrBuf *sb);
bool sb_reserve(StrBuf *sb, size_t add);
bool sb_putc(StrBuf *sb, char c);
bool sb_puts(StrBuf *sb, const char *s);
bool sb_putn(StrBuf *sb, const char *s, size_t n);
bool sb_printf(StrBuf *sb, const char *fmt, ...);
char *sb_take(StrBuf *sb);

char *pi_strdup(const char *s);
char *pi_strndup(const char *s, size_t n);
bool pi_starts_with(const char *s, const char *prefix);
bool pi_ends_with(const char *s, const char *suffix);
bool pi_icontains(const char *haystack, const char *needle);
int pi_strcasecmp(const char *a, const char *b);
char *pi_trim_inplace(char *s);

char *pi_path_join(const char *a, const char *b);
char *pi_path_resolve(const char *cwd, const char *path);
bool pi_mkdir_p(const char *path);
bool pi_file_exists(const char *path);
bool pi_is_dir(const char *path);
char *pi_read_file(const char *path, size_t *out_len);
bool pi_write_file_atomic(const char *path, const char *data, size_t len, int mode);
bool pi_write_file(const char *path, const char *data, size_t len);
char *pi_get_cwd(void);
char *pi_home_dir(void);
char *pi_cwd_slug(const char *cwd);
int64_t pi_now_ms(void);
int64_t pi_epoch_ms(void);
char *pi_iso_timestamp(void);
char *pi_iso_timestamp_utc(void);
char *pi_rand_id(void);
bool pi_glob_match(const char *pattern, const char *text);

typedef void (*PiPollTickFn)(void *userdata);
void pi_set_poll_tick(PiPollTickFn fn, void *userdata);
void pi_fire_poll_tick(void);

char *pi_base64_encode(const uint8_t *data, size_t len);
uint8_t *pi_base64_decode(const char *b64, size_t *out_len);

#endif /* PI_STR_H */
