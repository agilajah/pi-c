#ifndef PI_HTTP_H
#define PI_HTTP_H

#include "str.h"
#include <stdbool.h>
#include <stddef.h>
#include <signal.h>

typedef void (*HttpSseCallback)(const char *event, const char *data, void *userdata);

/* Headers array is NULL-terminated list of "Name: Value" strings.
 * Sensitive headers are written to a 0600 temp curl config file and unlinked.
 * Request body is sent via stdin so secrets never appear in argv and large
 * bodies never hit ARG_MAX. */
bool http_post_sse(
    const char *url,
    const char **headers,
    const char *body,
    HttpSseCallback sse_cb,
    void *userdata,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
);

bool http_post_json(
    const char *url,
    const char **headers,
    const char *body,
    StrBuf *resp_buf,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
);

bool http_post_form(
    const char *url,
    const char **headers,
    const char *form_body,
    StrBuf *resp_buf,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
);

bool http_get_json(
    const char *url,
    const char **headers,
    StrBuf *resp_buf,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
);

bool http_get_bounded(
    const char *url,
    const char **headers,
    size_t max_bytes,
    bool follow_redirects,
    StrBuf *resp_buf,
    char **redirect_url_out,
    bool *truncated_out,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
);

#endif /* PI_HTTP_H */
