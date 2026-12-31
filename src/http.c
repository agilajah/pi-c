#include "http.h"

#include "json.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#ifdef PI_USE_LIBCURL
#include <curl/curl.h>
#endif

static int ascii_tolower_ch(int c) {
    return (c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c;
}

static int ascii_strncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        int la = ascii_tolower_ch(ca);
        int lb = ascii_tolower_ch(cb);
        if (la != lb) return la - lb;
        if (ca == '\0') return 0;
    }
    return 0;
}

static bool ascii_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (ascii_strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

static void sb_put_curl_cfg_escaped(StrBuf *sb, const char *s) {
    for (const char *p = s; p && *p; p++) {
        if (*p == '\\' || *p == '"') {
            sb_putc(sb, '\\');
            sb_putc(sb, *p);
        } else if (*p == '\n' || *p == '\r') {
            continue;
        } else {
            sb_putc(sb, *p);
        }
    }
}

static void build_curl_config_buf(const char *url, const char **headers, StrBuf *out) {
    sb_init(out);
    sb_puts(out, "url = \"");
    sb_put_curl_cfg_escaped(out, url ? url : "");
    sb_puts(out, "\"\n");
    if (headers) {
        for (int i = 0; headers[i]; i++) {
            sb_puts(out, "header = \"");
            sb_put_curl_cfg_escaped(out, headers[i]);
            sb_puts(out, "\"\n");
        }
    }
}

static char g_curl_tmp_paths[16][64];
static bool g_curl_atexit_registered = false;

static void curl_tmp_atexit_cleanup(void) {
    for (int i = 0; i < 16; i++) {
        if (g_curl_tmp_paths[i][0]) {
            unlink(g_curl_tmp_paths[i]);
            g_curl_tmp_paths[i][0] = '\0';
        }
    }
}

static int curl_tmp_register(const char *path) {
    if (!g_curl_atexit_registered) {
        g_curl_atexit_registered = true;
        atexit(curl_tmp_atexit_cleanup);
    }
    for (int i = 0; i < 16; i++) {
        if (!g_curl_tmp_paths[i][0]) {
            snprintf(g_curl_tmp_paths[i], sizeof(g_curl_tmp_paths[i]), "%s", path);
            return i;
        }
    }
    return -1;
}

static void curl_tmp_unregister(int slot) {
    if (slot >= 0 && slot < 16) g_curl_tmp_paths[slot][0] = '\0';
}

static int64_t http_idle_timeout_ms(void) {
    const char *v = getenv("PI_HTTP_IDLE_TIMEOUT_MS");
    if (!v || !v[0]) return 120000;
    char *ep = NULL;
    long ms = strtol(v, &ep, 10);
    if (ep == v || ms <= 0) return 120000;
    return (int64_t)ms;
}

static int parse_http_status_from_headers(const char *hdr_path) {
    size_t len = 0;
    char *txt = pi_read_file(hdr_path, &len);
    if (!txt) return 0;
    int status = 0;
    char *p = txt;
    while (*p) {
        if (pi_starts_with(p, "HTTP/")) {
            char *sp = strchr(p, ' ');
            if (sp) {
                int code = atoi(sp + 1);
                if (code > 0) status = code;
            }
        }
        char *nl = strchr(p, '\n');
        if (!nl) break;
        p = nl + 1;
    }
    free(txt);
    return status;
}

static char *parse_last_location_from_headers(const char *hdr_path) {
    size_t len = 0;
    char *txt = pi_read_file(hdr_path, &len);
    if (!txt) return NULL;
    char *loc = NULL;
    char *p = txt;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        size_t l = strlen(p);
        while (l > 0 && (p[l - 1] == '\r' || p[l - 1] == ' ' || p[l - 1] == '\t')) p[--l] = '\0';
        if (ascii_strncasecmp(p, "Location:", 9) == 0) {
            char *val = p + 9;
            while (*val == ' ' || *val == '\t') val++;
            if (val[0]) {
                free(loc);
                loc = pi_strdup(val);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(txt);
    return loc;
}

typedef struct SseState {
    StrBuf line;
    StrBuf event;
    StrBuf data;
    bool has_data;
    HttpSseCallback cb;
    void *userdata;
} SseState;

static void sse_flush_event(SseState *st) {
    if (!st->has_data) {
        sb_reset(&st->event);
        return;
    }
    if (st->data.len > 0 && st->data.data[st->data.len - 1] == '\n') {
        st->data.data[--st->data.len] = '\0';
    }
    if (st->cb) {
        st->cb(st->event.len ? st->event.data : "", st->data.data ? st->data.data : "", st->userdata);
    }
    sb_reset(&st->event);
    sb_reset(&st->data);
    st->has_data = false;
}

static void sse_handle_line(SseState *st, char *line) {
    size_t n = strlen(line);
    if (n > 0 && line[n - 1] == '\r') line[--n] = '\0';
    if (n == 0) {
        sse_flush_event(st);
        return;
    }
    if (line[0] == ':') return; /* SSE comment */
    if (pi_starts_with(line, "event:")) {
        char *val = line + 6;
        if (*val == ' ') val++;
        sb_reset(&st->event);
        sb_puts(&st->event, val);
    } else if (pi_starts_with(line, "data:")) {
        char *val = line + 5;
        if (*val == ' ') val++;
        sb_puts(&st->data, val);
        sb_putc(&st->data, '\n');
        st->has_data = true;
    }
}

static void sse_feed(SseState *st, const char *buf, size_t n) {
    size_t i = 0;
    while (i < n) {
        const char *nl = (const char *)memchr(buf + i, '\n', n - i);
        if (!nl) {
            sb_putn(&st->line, buf + i, n - i);
            break;
        }
        size_t chunk = (size_t)(nl - (buf + i));
        if (chunk > 0) sb_putn(&st->line, buf + i, chunk);
        sb_putc(&st->line, '\0');
        if (st->line.data) sse_handle_line(st, st->line.data);
        sb_reset(&st->line);
        i += chunk + 1;
    }
}

/* ---------- Native POSIX HTTP/1.1 Keep-Alive Client (for http://) ---------- */

typedef struct HttpKaSlot {
    int fd;
    char host[256];
    char port[16];
    int64_t last_used_ms;
} HttpKaSlot;

static HttpKaSlot g_ka = { .fd = -1, .host = {0}, .port = {0}, .last_used_ms = 0 };
static bool g_sigpipe_ignored = false;

static void ka_close(void) {
    if (g_ka.fd >= 0) {
        close(g_ka.fd);
        g_ka.fd = -1;
    }
    g_ka.host[0] = '\0';
    g_ka.port[0] = '\0';
    g_ka.last_used_ms = 0;
}

static int ka_take(const char *host, const char *port) {
    if (g_ka.fd < 0) return -1;
    int64_t now = pi_now_ms();
    if (now - g_ka.last_used_ms > 60000 ||
        strcmp(g_ka.host, host) != 0 ||
        strcmp(g_ka.port, port) != 0) {
        ka_close();
        return -1;
    }
    /* Quick non-blocking check to reject sockets already closed by the peer. */
    struct pollfd pfd = { .fd = g_ka.fd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, 0);
    if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        ka_close();
        return -1;
    }
    if (pr > 0 && (pfd.revents & POLLIN)) {
        char tmp;
        ssize_t n = recv(g_ka.fd, &tmp, 1, MSG_PEEK | MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            ka_close();
            return -1;
        }
    }
    int fd = g_ka.fd;
    g_ka.fd = -1;
    g_ka.host[0] = '\0';
    g_ka.port[0] = '\0';
    g_ka.last_used_ms = 0;
    return fd;
}

static void ka_store(int fd, const char *host, const char *port) {
    if (fd < 0) return;
    ka_close();
    if (strlen(host) >= sizeof(g_ka.host) || strlen(port) >= sizeof(g_ka.port)) {
        close(fd);
        return;
    }
    g_ka.fd = fd;
    strcpy(g_ka.host, host);
    strcpy(g_ka.port, port);
    g_ka.last_used_ms = pi_now_ms();
}

static bool parse_http_url(
    const char *url,
    char *host_out, size_t host_cap,
    char *port_out, size_t port_cap,
    char *host_hdr_out, size_t host_hdr_cap,
    const char **path_out
) {
    if (!url || ascii_strncasecmp(url, "http://", 7) != 0) return false;
    const char *p = url + 7;
    if (!*p) return false;

    const char *host_start = p;
    const char *host_end = NULL;
    const char *port_start = NULL;
    const char *port_end = NULL;

    if (*p == '[') {
        host_start = p + 1;
        const char *rb = strchr(host_start, ']');
        if (!rb || rb == host_start) return false;
        host_end = rb;
        p = rb + 1;
        if (*p == ':') {
            port_start = p + 1;
            port_end = port_start;
            while (*port_end && *port_end != '/' && *port_end != '?' && *port_end != '#') port_end++;
            p = port_end;
        }
    } else {
        while (*p && *p != ':' && *p != '/' && *p != '?' && *p != '#') p++;
        host_end = p;
        if (*p == ':') {
            port_start = p + 1;
            port_end = port_start;
            while (*port_end && *port_end != '/' && *port_end != '?' && *port_end != '#') port_end++;
            p = port_end;
        }
    }

    if (host_end == host_start) return false;
    /* Reject userinfo URLs (user:pass@host) and let curl handle them. */
    for (const char *q = host_start; q < host_end; q++) {
        if (*q == '@') return false;
    }

    size_t hlen = (size_t)(host_end - host_start);
    if (hlen >= host_cap) return false;
    memcpy(host_out, host_start, hlen);
    host_out[hlen] = '\0';

    if (port_start && port_end > port_start) {
        size_t plen = (size_t)(port_end - port_start);
        if (plen >= port_cap) return false;
        for (size_t i = 0; i < plen; i++) {
            if (port_start[i] < '0' || port_start[i] > '9') return false;
        }
        memcpy(port_out, port_start, plen);
        port_out[plen] = '\0';
    } else {
        if (port_cap < 3) return false;
        strcpy(port_out, "80");
    }

    const char *auth_start = url + 7;
    size_t alen = (size_t)(p - auth_start);
    if (alen == 0 || alen >= host_hdr_cap) return false;
    memcpy(host_hdr_out, auth_start, alen);
    host_hdr_out[alen] = '\0';

    *path_out = (*p == '/') ? p : "/";
    return true;
}

static int connect_tcp(const char *host, const char *port, StrBuf *err_buf) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, port, &hints, &res);
    if (gai != 0) {
        if (err_buf) sb_printf(err_buf, "DNS lookup failed for %s: %s", host, gai_strerror(gai));
        return -1;
    }

    int fd = -1;
    int last_errno = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            last_errno = errno;
            continue;
        }
#ifdef SO_NOSIGPIPE
        int nosig = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
        int nodelay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        last_errno = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0 && err_buf) {
        sb_printf(err_buf, "connect(%s:%s) failed: %s", host, port, strerror(last_errno));
    }
    return fd;
}

static bool send_all_http(int fd, const char *data, size_t len, volatile sig_atomic_t *abort_flag, bool *aborted_out, bool *timed_out_out) {
    size_t sent = 0;
    int64_t idle_ms = http_idle_timeout_ms();
    int64_t last_io = pi_now_ms();
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (sent < len) {
        if (abort_flag && *abort_flag) {
            if (aborted_out) *aborted_out = true;
            return false;
        }
        if (pi_now_ms() - last_io >= idle_ms) {
            if (timed_out_out) *timed_out_out = true;
            return false;
        }
        ssize_t n = send(fd, data + sent, len - sent, flags);
        if (n > 0) {
            sent += (size_t)n;
            last_io = pi_now_ms();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, 50);
            pi_fire_poll_tick();
            if (pr < 0 && errno != EINTR) return false;
            continue;
        }
        return false;
    }
    return true;
}

static ssize_t recv_http(int fd, char *buf, size_t cap, volatile sig_atomic_t *abort_flag, bool *aborted_out, bool *timed_out_out) {
    int64_t idle_ms = http_idle_timeout_ms();
    int64_t last_io = pi_now_ms();
    for (;;) {
        if (abort_flag && *abort_flag) {
            if (aborted_out) *aborted_out = true;
            return -2;
        }
        if (pi_now_ms() - last_io >= idle_ms) {
            if (timed_out_out) *timed_out_out = true;
            return -3;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 50);
        pi_fire_poll_tick();
        if (pr == 0) continue;
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ssize_t n = recv(fd, buf, cap, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return n;
    }
}

static bool header_has_name(const char *hdr, const char *name_colon) {
    size_t n = strlen(name_colon);
    return ascii_strncasecmp(hdr, name_colon, n) == 0;
}

static void emit_body_slice(
    const char *data,
    size_t len,
    int http_status,
    bool sse_mode,
    HttpSseCallback sse_cb,
    SseState *sse,
    StrBuf *resp_buf,
    size_t max_bytes,
    bool *hit_cap_out,
    bool *truncated_out,
    StrBuf *raw_err
) {
    if (len == 0) return;
    if (resp_buf) {
        if (max_bytes > 0) {
            size_t rem = (resp_buf->len < max_bytes) ? (max_bytes - resp_buf->len) : 0;
            if (len > rem) {
                if (rem > 0) sb_putn(resp_buf, data, rem);
                if (hit_cap_out) *hit_cap_out = true;
                if (truncated_out) *truncated_out = true;
            } else {
                sb_putn(resp_buf, data, len);
            }
        } else {
            sb_putn(resp_buf, data, len);
        }
    }
    if (http_status >= 400 && raw_err && raw_err->len < 600) {
        size_t take = 600 - raw_err->len;
        if (take > len) take = len;
        sb_putn(raw_err, data, take);
    }
    if (sse_mode && sse_cb && http_status >= 200 && http_status < 300) {
        sse_feed(sse, data, len);
    }
}

typedef enum ChunkPhase {
    CH_SIZE = 0,
    CH_DATA,
    CH_CRLF,
    CH_TRAILERS,
    CH_DONE
} ChunkPhase;

typedef struct ChunkDec {
    ChunkPhase phase;
    size_t rem;
    StrBuf line;
    bool crlf_saw_cr;
} ChunkDec;

static bool chunk_dec_feed(
    ChunkDec *cd,
    const char *buf,
    size_t len,
    int http_status,
    bool sse_mode,
    HttpSseCallback sse_cb,
    SseState *sse,
    StrBuf *resp_buf,
    size_t max_bytes,
    bool *hit_cap_out,
    bool *truncated_out,
    StrBuf *raw_err,
    bool *err_out
) {
    size_t i = 0;
    while (i < len && cd->phase != CH_DONE) {
        if (hit_cap_out && *hit_cap_out) return true;
        if (cd->phase == CH_SIZE) {
            const char *nl = (const char *)memchr(buf + i, '\n', len - i);
            if (!nl) {
                sb_putn(&cd->line, buf + i, len - i);
                return false;
            }
            size_t part = (size_t)(nl - (buf + i));
            if (part > 0) sb_putn(&cd->line, buf + i, part);
            i += part + 1;
            const char *s = cd->line.data ? cd->line.data : "";
            while (*s == ' ' || *s == '\t') s++;
            if (*s == '\0' || *s == '\r') {
                sb_reset(&cd->line);
                continue;
            }
            char *endp = NULL;
            unsigned long sz = strtoul(s, &endp, 16);
            if (endp == s) {
                if (err_out) *err_out = true;
                return true;
            }
            sb_reset(&cd->line);
            cd->rem = (size_t)sz;
            cd->phase = (cd->rem == 0) ? CH_TRAILERS : CH_DATA;
        } else if (cd->phase == CH_DATA) {
            size_t avail = len - i;
            size_t take = (avail < cd->rem) ? avail : cd->rem;
            emit_body_slice(buf + i, take, http_status, sse_mode, sse_cb, sse, resp_buf, max_bytes, hit_cap_out, truncated_out, raw_err);
            i += take;
            cd->rem -= take;
            if (hit_cap_out && *hit_cap_out) return true;
            if (cd->rem == 0) {
                cd->phase = CH_CRLF;
                cd->crlf_saw_cr = false;
            }
        } else if (cd->phase == CH_CRLF) {
            char c = buf[i++];
            if (c == '\n') {
                cd->phase = CH_SIZE;
            } else if (c == '\r') {
                cd->crlf_saw_cr = true;
            } else {
                if (err_out) *err_out = true;
                return true;
            }
        } else if (cd->phase == CH_TRAILERS) {
            const char *nl = (const char *)memchr(buf + i, '\n', len - i);
            if (!nl) {
                sb_putn(&cd->line, buf + i, len - i);
                return false;
            }
            size_t part = (size_t)(nl - (buf + i));
            if (part > 0) sb_putn(&cd->line, buf + i, part);
            i += part + 1;
            const char *s = cd->line.data ? cd->line.data : "";
            size_t slen = cd->line.len;
            if (slen == 0 || (slen == 1 && s[0] == '\r')) {
                sb_reset(&cd->line);
                cd->phase = CH_DONE;
                return true;
            }
            sb_reset(&cd->line);
        }
    }
    return cd->phase == CH_DONE;
}

static bool run_curl_request(
    const char *method,
    const char *url,
    const char **headers,
    const char *body,
    bool sse_mode,
    HttpSseCallback sse_cb,
    StrBuf *resp_buf,
    void *userdata,
    size_t max_bytes,
    bool follow_redirects,
    char **redirect_url_out,
    bool *truncated_out,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
);

#ifndef PI_USE_LIBCURL
/* ---------- Unix-socket HTTP/2 connection pool client (pi-http-pool) ---------- */

static void pool_fill_sockaddr(struct sockaddr_un *sa, const char *path) {
    memset(sa, 0, sizeof(*sa));
    sa->sun_family = AF_UNIX;
    snprintf(sa->sun_path, sizeof(sa->sun_path), "%s", path);
}

/* Returns a connected AF_UNIX fd, or -1 when the pool socket is unreachable. */
static int pool_connect(const char *path) {
    if (!path || !path[0]) return -1;
    struct sockaddr_un sa;
    pool_fill_sockaddr(&sa, path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&sa, (socklen_t)sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
#ifdef SO_NOSIGPIPE
    int nosig = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif
    return fd;
}

typedef struct PoolWriteState {
    int fd;
    const char *data;
    size_t len;
    size_t off;
    volatile sig_atomic_t *abort_flag;
    bool aborted;
    bool timed_out;
} PoolWriteState;

/* Non-blocking send loop: polls POLLOUT, checks abort every ~100ms. */
static bool pool_write_all(PoolWriteState *w) {
    int64_t idle_ms = http_idle_timeout_ms();
    int64_t last_io = pi_now_ms();
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (w->off < w->len) {
        if (w->abort_flag && *w->abort_flag) {
            w->aborted = true;
            return false;
        }
        if (pi_now_ms() - last_io >= idle_ms) {
            w->timed_out = true;
            return false;
        }
        ssize_t n = send(w->fd, w->data + w->off, w->len - w->off, flags);
        if (n > 0) {
            w->off += (size_t)n;
            last_io = pi_now_ms();
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = { .fd = w->fd, .events = POLLOUT, .revents = 0 };
            int pr = poll(&pfd, 1, 100);
            pi_fire_poll_tick();
            if (pr < 0 && errno != EINTR) return false;
            continue;
        }
        return false;
    }
    return true;
}

static bool pool_write(PoolWriteState *w, const char *data, size_t len) {
    PoolWriteState nw = *w;
    nw.data = data;
    nw.len = len;
    nw.off = 0;
    bool ok = pool_write_all(&nw);
    w->aborted = nw.aborted;
    w->timed_out = nw.timed_out;
    return ok;
}

/* Non-blocking recv loop: polls POLLIN, checks abort every ~100ms.
 * Returns >0 bytes read, 0 on EOF, <0 on error/timeout/abort. */
static ssize_t pool_recv(int fd, char *buf, size_t cap, volatile sig_atomic_t *abort_flag, bool *aborted_out, bool *timed_out_out) {
    int64_t idle_ms = http_idle_timeout_ms();
    int64_t last_io = pi_now_ms();
    for (;;) {
        if (abort_flag && *abort_flag) {
            if (aborted_out) *aborted_out = true;
            return -2;
        }
        if (pi_now_ms() - last_io >= idle_ms) {
            if (timed_out_out) *timed_out_out = true;
            return -3;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 100);
        pi_fire_poll_tick();
        if (pr == 0) continue;
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        ssize_t n = recv(fd, buf, cap, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n > 0) last_io = pi_now_ms();
        return n;
    }
}

/* Read one '\n'-terminated line from the pool socket (without the '\n').
 * Returns true when a line was obtained; sets *eof_out when the peer closed. */
static bool pool_read_line(
    int fd,
    StrBuf *line,
    char *tmp,
    size_t tmp_cap,
    StrBuf *pushback,
    volatile sig_atomic_t *abort_flag,
    bool *aborted_out,
    bool *timed_out_out,
    bool *eof_out
) {
    sb_reset(line);
    if (eof_out) *eof_out = false;
    for (;;) {
        ssize_t n = pool_recv(fd, tmp, tmp_cap, abort_flag, aborted_out, timed_out_out);
        if (n <= 0) {
            if (n == 0 && eof_out) *eof_out = true;
            return false;
        }
        const char *nl = (const char *)memchr(tmp, '\n', (size_t)n);
        if (nl) {
            size_t part = (size_t)(nl - tmp);
            if (part > 0) sb_putn(line, tmp, part);
            sb_putc(line, '\0');
            /* Bytes after the newline already belong to the response body. */
            size_t rest = (size_t)n - part - 1;
            if (rest > 0 && pushback) sb_putn(pushback, nl + 1, rest);
            return true;
        }
        sb_putn(line, tmp, (size_t)n);
        if (line->len > 65536) {
            sb_putc(line, '\0');
            return true; /* oversized line: bail out, parser will reject it */
        }
    }
}

static bool run_unix_pool_request(
    const char *sock_path,
    const char *method,
    const char *url,
    const char **headers,
    const char *body,
    bool sse_mode,
    HttpSseCallback sse_cb,
    StrBuf *resp_buf,
    void *userdata,
    size_t max_bytes,
    bool follow_redirects,
    char **redirect_url_out,
    bool *truncated_out,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf,
    bool *conn_failed_out
) {
    if (out_status) *out_status = 0;
    if (redirect_url_out) *redirect_url_out = NULL;
    if (truncated_out) *truncated_out = false;
    if (conn_failed_out) *conn_failed_out = false;

    int fd = pool_connect(sock_path);
    if (fd < 0) {
        /* Never sent anything: caller may fall back to run_curl_request(). */
        if (conn_failed_out) *conn_failed_out = true;
        return false;
    }

    const char *eff_method = (method && method[0]) ? method : "POST";
    size_t blen = 0;
    if (body && strcmp(eff_method, "GET") != 0 && strcmp(eff_method, "HEAD") != 0) {
        blen = strlen(body);
    }

    /* Line 1: request header JSON, newline terminated.
     * json_write_escaped() emits its own surrounding quotes. */
    StrBuf req;
    sb_init(&req);
    sb_puts(&req, "{\"method\":");
    json_write_escaped(&req, eff_method);
    sb_puts(&req, ",\"url\":");
    json_write_escaped(&req, url ? url : "");
    sb_puts(&req, ",\"headers\":[");
    if (headers) {
        bool first = true;
        for (int i = 0; headers[i]; i++) {
            if (!first) sb_putc(&req, ',');
            first = false;
            json_write_escaped(&req, headers[i]);
        }
    }
    sb_puts(&req, "],\"sse\":");
    sb_puts(&req, sse_mode ? "true" : "false");
    sb_puts(&req, ",\"follow_redirects\":");
    sb_puts(&req, follow_redirects ? "true" : "false");
    sb_printf(&req, ",\"max_bytes\":%zu", max_bytes);
    sb_printf(&req, ",\"body_len\":%zu}\n", blen);

    PoolWriteState w;
    memset(&w, 0, sizeof(w));
    w.fd = fd;
    w.abort_flag = abort_flag;

    bool hdr_ok = pool_write(&w, req.data ? req.data : "", req.len);
    sb_free(&req);
    if (!hdr_ok) {
        close(fd);
        if (w.aborted) {
            if (err_buf) sb_puts(err_buf, "request aborted");
        } else if (w.timed_out) {
            if (out_status) *out_status = 408;
            if (err_buf) sb_puts(err_buf, "HTTP idle timeout");
        } else if (err_buf) {
            sb_puts(err_buf, "http pool socket write failed");
        }
        return false;
    }

    if (blen > 0) {
        bool bok = pool_write(&w, body, blen);
        if (!bok) {
            close(fd);
            if (w.aborted) {
                if (err_buf) sb_puts(err_buf, "request aborted");
            } else if (w.timed_out) {
                if (out_status) *out_status = 408;
                if (err_buf) sb_puts(err_buf, "HTTP idle timeout");
            } else if (err_buf) {
                sb_puts(err_buf, "http pool socket write failed");
            }
            return false;
        }
    }

    /* Line 1 of the response: status/location/error/truncated JSON. */
    StrBuf line;
    sb_init(&line);
    StrBuf pushback;
    sb_init(&pushback);
    char tmp[8192];
    bool aborted = false;
    bool timed_out = false;
    int http_status = 0;
    char *loc_url = NULL;
    bool srv_truncated = false;
    StrBuf srv_error;
    sb_init(&srv_error);

    if (!pool_read_line(fd, &line, tmp, sizeof(tmp), &pushback, abort_flag, &aborted, &timed_out, NULL)) {
        close(fd);
        sb_free(&line);
        sb_free(&pushback);
        sb_free(&srv_error);
        if (aborted) {
            if (err_buf) sb_puts(err_buf, "request aborted");
        } else if (timed_out) {
            if (out_status) *out_status = 408;
            if (err_buf) sb_puts(err_buf, "HTTP idle timeout");
        } else if (err_buf) {
            sb_puts(err_buf, "http pool closed connection before response header");
        }
        return false;
    }

    {
        char jerr[128] = {0};
        JsonVal *hv = json_parse(line.data ? line.data : "", jerr, sizeof(jerr));
        if (!hv || hv->type != JSON_OBJ) {
            json_free(hv);
            sb_free(&line);
            close(fd);
            sb_free(&pushback);
            sb_free(&srv_error);
            if (err_buf) sb_puts(err_buf, "http pool returned malformed response header");
            return false;
        }
        http_status = (int)json_get_num(hv, "status", 0);
        const char *loc = json_get_str(hv, "location", "");
        if (loc && loc[0]) {
            free(loc_url);
            loc_url = pi_strdup(loc);
        }
        const char *errs = json_get_str(hv, "error", "");
        if (errs && errs[0]) sb_puts(&srv_error, errs);
        srv_truncated = json_get_bool(hv, "truncated", false);
        json_free(hv);
    }
    sb_free(&line);

    if (out_status) *out_status = http_status;
    if (srv_truncated && truncated_out) *truncated_out = true;

    if (srv_error.len > 0) {
        if (err_buf) sb_putn(err_buf, srv_error.data, srv_error.len);
        free(loc_url);
        sb_free(&srv_error);
        sb_free(&pushback);
        close(fd);
        return false;
    }

    bool is_redirect = (http_status == 301 || http_status == 302 || http_status == 303 ||
                        http_status == 307 || http_status == 308);
    if (!follow_redirects && is_redirect && redirect_url_out && loc_url) {
        *redirect_url_out = loc_url;
        loc_url = NULL;
    }
    free(loc_url);

    /* Raw response body chunks until EOF -> SSE parser or resp_buf. */
    SseState sse;
    memset(&sse, 0, sizeof(sse));
    sb_init(&sse.line);
    sb_init(&sse.event);
    sb_init(&sse.data);
    sse.cb = sse_cb;
    sse.userdata = userdata;

    StrBuf raw_err;
    sb_init(&raw_err);

    bool hit_cap = false;
    bool body_complete = false;
    if (pushback.len > 0) {
        emit_body_slice(pushback.data, pushback.len, http_status, sse_mode, sse_cb, &sse, resp_buf, max_bytes, &hit_cap, truncated_out, &raw_err);
        sb_reset(&pushback);
    }
    while (!hit_cap) {
        ssize_t n = pool_recv(fd, tmp, sizeof(tmp), abort_flag, &aborted, &timed_out);
        if (n == 0) {
            body_complete = true;
            break;
        }
        if (n < 0) break;
        emit_body_slice(tmp, (size_t)n, http_status, sse_mode, sse_cb, &sse, resp_buf, max_bytes, &hit_cap, truncated_out, &raw_err);
    }

    sb_free(&pushback);
    close(fd);

    if (sse_mode && sse_cb && http_status >= 200 && http_status < 300) {
        if (sse.line.len > 0) {
            sb_putc(&sse.line, '\0');
            sse_handle_line(&sse, sse.line.data);
        }
        sse_flush_event(&sse);
    }

    if (timed_out && out_status) *out_status = 408;
    bool redirect_passthrough = !follow_redirects && is_redirect &&
                                redirect_url_out && *redirect_url_out != NULL;
    bool ok = !aborted && !timed_out && (body_complete || hit_cap) && (
        (http_status >= 200 && http_status < 300) || redirect_passthrough
    );
    if (!ok && err_buf) {
        if (aborted) {
            sb_puts(err_buf, "request aborted");
        } else if (timed_out) {
            sb_puts(err_buf, "HTTP idle timeout");
        } else if (http_status >= 400) {
            sb_printf(err_buf, "HTTP %d", http_status);
            if (raw_err.len > 0) {
                sb_puts(err_buf, ": ");
                sb_putn(err_buf, raw_err.data, raw_err.len);
            }
        } else if (!body_complete) {
            sb_puts(err_buf, "http pool closed connection before complete response");
        } else {
            sb_printf(err_buf, "HTTP request failed (HTTP %d)", http_status);
        }
    }

    sb_free(&sse.line);
    sb_free(&sse.event);
    sb_free(&sse.data);
    sb_free(&raw_err);
    sb_free(&srv_error);
    return ok;
}

/* ---------- pi-http-pool lazy auto-start ---------- */

static bool g_pool_tried = false;
static pid_t g_pool_pid = -1;
static pid_t g_pool_owner_pid = -1;
static char g_pool_sock_path[128] = {0};

static void pool_atexit_cleanup(void) {
    if (g_pool_owner_pid != getpid()) return;
    if (g_pool_pid > 0) {
        kill(g_pool_pid, SIGTERM);
        for (int i = 0; i < 20; i++) {
            int wst = 0;
            pid_t r = waitpid(g_pool_pid, &wst, WNOHANG);
            if (r == g_pool_pid || r < 0) {
                g_pool_pid = -1;
                break;
            }
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
        if (g_pool_pid > 0) {
            kill(g_pool_pid, SIGKILL);
            int wst = 0;
            waitpid(g_pool_pid, &wst, 0);
            g_pool_pid = -1;
        }
    }
    if (g_pool_sock_path[0]) {
        unlink(g_pool_sock_path);
        g_pool_sock_path[0] = '\0';
    }
}

/* Directory containing the running executable, or "" when unknown. */
static void pool_exe_dir(char *out, size_t cap) {
    out[0] = '\0';
#ifdef __APPLE__
    uint32_t sz = (uint32_t)cap;
    if (_NSGetExecutablePath(out, &sz) == 0) {
        char *slash = strrchr(out, '/');
        if (slash) {
            *slash = '\0';
            return;
        }
    }
    out[0] = '\0';
#else
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    if (n > 0 && (size_t)n < cap) {
        out[n] = '\0';
        char *slash = strrchr(out, '/');
        if (slash) {
            *slash = '\0';
            return;
        }
    }
    out[0] = '\0';
#endif
}

/* Locate the pi-http-pool binary: next to this executable, then on PATH. */
static bool pool_find_binary(char *out, size_t cap) {
    char dir[1024];
    pool_exe_dir(dir, sizeof(dir));
    if (dir[0]) {
        snprintf(out, cap, "%s/pi-http-pool", dir);
        if (access(out, X_OK) == 0) return true;
    }
    const char *path = getenv("PATH");
    if (path && path[0]) {
        const char *p = path;
        while (*p) {
            const char *colon = strchr(p, ':');
            size_t len = colon ? (size_t)(colon - p) : strlen(p);
            if (len > 0 && len + 32 < cap) {
                memcpy(out, p, len);
                out[len] = '\0';
                strcat(out, "/pi-http-pool");
                if (access(out, X_OK) == 0) return true;
            }
            if (!colon) break;
            p = colon + 1;
        }
    }
    out[0] = '\0';
    return false;
}

/* Returns the pool socket path to use, or NULL when pooling is unavailable. */
static const char *ensure_http_pool_sock(void) {
    const char *env_sock = getenv("PI_HTTP_POOL_SOCK");
    if (env_sock && env_sock[0]) return env_sock;
    const char *disabled = getenv("PI_HTTP_POOL");
    if (disabled && strcmp(disabled, "0") == 0) return NULL;
    if (g_pool_tried) return g_pool_sock_path[0] ? g_pool_sock_path : NULL;
    g_pool_tried = true;

    char bin[1200];
    if (!pool_find_binary(bin, sizeof(bin))) return NULL;

    static unsigned pool_seq = 0;
    char sock_path[sizeof(g_pool_sock_path)];
    snprintf(sock_path, sizeof(sock_path), "/tmp/pi_hpool_%ld_%u.sock", (long)getpid(), pool_seq++);

    char pid_arg[32];
    snprintf(pid_arg, sizeof(pid_arg), "%ld", (long)getpid());

    pid_t pid = fork();
    if (pid < 0) return NULL;
    if (pid == 0) {
        if (setsid() < 0) (void)setpgid(0, 0);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        char *argv[8];
        int argc = 0;
        argv[argc++] = bin;
        argv[argc++] = (char *)"--socket";
        argv[argc++] = sock_path;
        argv[argc++] = (char *)"--parent-pid";
        argv[argc++] = pid_arg;
        argv[argc++] = (char *)"--idle-timeout";
        argv[argc++] = (char *)"180";
        argv[argc] = NULL;
        execv(bin, argv);
        _exit(127);
    }

    bool ready = false;
    for (int i = 0; i < 50; i++) {
        int fd = pool_connect(sock_path);
        if (fd >= 0) {
            close(fd);
            ready = true;
            break;
        }
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    if (!ready) {
        kill(pid, SIGTERM);
        int wst = 0;
        waitpid(pid, &wst, 0);
        unlink(sock_path);
        return NULL;
    }

    g_pool_owner_pid = getpid();
    g_pool_pid = pid;
    snprintf(g_pool_sock_path, sizeof(g_pool_sock_path), "%s", sock_path);
    setenv("PI_HTTP_POOL_SOCK", g_pool_sock_path, 1);
    atexit(pool_atexit_cleanup);
    return g_pool_sock_path;
}
#endif /* !PI_USE_LIBCURL */

#ifdef PI_USE_LIBCURL
/* ---------- Optional in-process libcurl persistent easy/multi transport ---------- */

static CURLM *g_libcurl_multi = NULL;
static bool g_libcurl_atexit_registered = false;

static void libcurl_atexit_cleanup(void) {
    if (g_libcurl_multi) {
        curl_multi_cleanup(g_libcurl_multi);
        g_libcurl_multi = NULL;
    }
    curl_global_cleanup();
}

typedef struct LibcurlCtx {
    bool sse_mode;
    HttpSseCallback sse_cb;
    SseState *sse;
    StrBuf *resp_buf;
    StrBuf *raw_err;
    size_t max_bytes;
    bool hit_cap;
    bool *truncated_out;
    int http_status;
    char *redirect_url;
    bool follow_redirects;
} LibcurlCtx;

static size_t libcurl_write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    LibcurlCtx *c = (LibcurlCtx *)ud;
    size_t n = size * nmemb;
    if (n == 0) return 0;
    emit_body_slice(ptr, n, c->http_status, c->sse_mode, c->sse_cb, c->sse, c->resp_buf,
                    c->max_bytes, &c->hit_cap, c->truncated_out, c->raw_err);
    if (c->hit_cap) return 0; /* abort transfer: max_bytes reached */
    return n;
}

static size_t libcurl_header_cb(char *buffer, size_t size, size_t nitems, void *ud) {
    LibcurlCtx *c = (LibcurlCtx *)ud;
    size_t n = size * nitems;
    if (n >= 5 && ascii_strncasecmp(buffer, "HTTP/", 5) == 0) {
        char *sp = (char *)memchr(buffer, ' ', n);
        if (sp) c->http_status = atoi(sp + 1);
    } else if (n >= 9 && ascii_strncasecmp(buffer, "Location:", 9) == 0) {
        char *v = buffer + 9;
        size_t rem = n - 9;
        while (rem > 0 && (*v == ' ' || *v == '\t')) { v++; rem--; }
        while (rem > 0 && (v[rem - 1] == '\r' || v[rem - 1] == '\n' || v[rem - 1] == ' ')) rem--;
        if (rem > 0 && !c->follow_redirects) {
            free(c->redirect_url);
            c->redirect_url = pi_strndup(v, rem);
        }
    }
    return n;
}

static bool run_libcurl_request(
    const char *method,
    const char *url,
    const char **headers,
    const char *body,
    bool sse_mode,
    HttpSseCallback sse_cb,
    StrBuf *resp_buf,
    void *userdata,
    size_t max_bytes,
    bool follow_redirects,
    char **redirect_url_out,
    bool *truncated_out,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    (void)userdata;
    if (out_status) *out_status = 0;
    if (redirect_url_out) *redirect_url_out = NULL;
    if (truncated_out) *truncated_out = false;

    if (!g_libcurl_atexit_registered) {
        g_libcurl_atexit_registered = true;
        curl_global_init(CURL_GLOBAL_DEFAULT);
        atexit(libcurl_atexit_cleanup);
    }
    if (!g_libcurl_multi) g_libcurl_multi = curl_multi_init();
    if (!g_libcurl_multi) {
        if (err_buf) sb_puts(err_buf, "curl_multi_init failed");
        return false;
    }

    SseState sse;
    memset(&sse, 0, sizeof(sse));
    sb_init(&sse.line);
    sb_init(&sse.event);
    sb_init(&sse.data);
    sse.cb = sse_cb;
    sse.userdata = userdata;

    StrBuf raw_err;
    sb_init(&raw_err);

    LibcurlCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sse_mode = sse_mode;
    ctx.sse_cb = sse_cb;
    ctx.sse = &sse;
    ctx.resp_buf = resp_buf;
    ctx.raw_err = &raw_err;
    ctx.max_bytes = max_bytes;
    ctx.truncated_out = truncated_out;
    ctx.follow_redirects = follow_redirects;

    CURL *eh = curl_easy_init();
    if (!eh) {
        sb_free(&sse.line); sb_free(&sse.event); sb_free(&sse.data); sb_free(&raw_err);
        if (err_buf) sb_puts(err_buf, "curl_easy_init failed");
        return false;
    }

    struct curl_slist *hdr_list = NULL;
    if (headers) {
        for (int i = 0; headers[i]; i++) {
            hdr_list = curl_slist_append(hdr_list, headers[i]);
        }
    }
    /* Suppress curl's automatic "Expect: 100-continue" (same as run_curl_request). */
    hdr_list = curl_slist_append(hdr_list, "Expect:");

    curl_easy_setopt(eh, CURLOPT_URL, url ? url : "");
    curl_easy_setopt(eh, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, follow_redirects ? 1L : 0L);
    curl_easy_setopt(eh, CURLOPT_HTTPHEADER, hdr_list);
    curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, libcurl_write_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(eh, CURLOPT_HEADERFUNCTION, libcurl_header_cb);
    curl_easy_setopt(eh, CURLOPT_HEADERDATA, &ctx);
#ifdef CURL_HTTP_VERSION_2TLS
    curl_easy_setopt(eh, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
#endif
    if (sse_mode) curl_easy_setopt(eh, CURLOPT_BUFFERSIZE, 16384L);
    const char *eff_method = (method && method[0]) ? method : "POST";
    if (strcmp(eff_method, "GET") == 0) {
        curl_easy_setopt(eh, CURLOPT_HTTPGET, 1L);
    } else if (strcmp(eff_method, "HEAD") == 0) {
        curl_easy_setopt(eh, CURLOPT_NOBODY, 1L);
    } else {
        curl_easy_setopt(eh, CURLOPT_CUSTOMREQUEST, eff_method);
        curl_easy_setopt(eh, CURLOPT_POSTFIELDS, body ? body : "");
        curl_easy_setopt(eh, CURLOPT_POSTFIELDSIZE, (long)(body ? strlen(body) : 0));
    }

    curl_multi_add_handle(g_libcurl_multi, eh);

    CURLcode last_res = CURLE_OK;
    bool aborted = false;
    bool timed_out = false;
    int64_t idle_ms = http_idle_timeout_ms();
    int64_t last_io = pi_now_ms();

    for (;;) {
        if (abort_flag && *abort_flag) {
            aborted = true;
            break;
        }
        if (pi_now_ms() - last_io >= idle_ms) {
            timed_out = true;
            break;
        }
        int still_running = 0;
        CURLMcode mc = curl_multi_perform(g_libcurl_multi, &still_running);
        if (mc != CURLM_E_OK) {
            last_res = CURLE_FAILED_INIT;
            break;
        }
        int msgs_left = 0;
        CURLMsg *m;
        bool done = false;
        while ((m = curl_multi_info_read(g_libcurl_multi, &msgs_left))) {
            if (m->msg == CURLMSG_DONE) {
                last_res = m->data.result;
                done = true;
                break;
            }
        }
        if (done || still_running == 0) break;
        if (ctx.hit_cap) break;
#ifdef CURLM_VERSION_NUM
        curl_multi_poll(g_libcurl_multi, NULL, 0, 100, NULL);
#else
        struct timespec pts = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000 };
        nanosleep(&pts, NULL);
#endif
        pi_fire_poll_tick();
        if (ctx.http_status >= 200 && ctx.http_status < 300) last_io = pi_now_ms();
    }

    curl_multi_remove_handle(g_libcurl_multi, eh);
    curl_easy_cleanup(eh);
    curl_slist_free_all(hdr_list);

    if (sse_mode && sse_cb && ctx.http_status >= 200 && ctx.http_status < 300) {
        if (sse.line.len > 0) {
            sb_putc(&sse.line, '\0');
            sse_handle_line(&sse, sse.line.data);
        }
        sse_flush_event(&sse);
    }

    int http_status = ctx.http_status;
    if (out_status) *out_status = http_status;
    bool is_redirect = (http_status == 301 || http_status == 302 || http_status == 303 ||
                        http_status == 307 || http_status == 308);
    if (!follow_redirects && is_redirect && redirect_url_out && ctx.redirect_url) {
        *redirect_url_out = ctx.redirect_url;
        ctx.redirect_url = NULL;
    }
    free(ctx.redirect_url);

    bool ok = !aborted && !timed_out && (
        (last_res == CURLE_OK && http_status >= 200 && http_status < 300) ||
        (ctx.hit_cap && http_status >= 200 && http_status < 300) ||
        (!follow_redirects && last_res == CURLE_OK && is_redirect)
    );
    if (!ok && err_buf) {
        if (aborted) sb_puts(err_buf, "request aborted");
        else if (timed_out) { if (out_status) *out_status = 408; sb_puts(err_buf, "HTTP idle timeout"); }
        else if (http_status >= 400) {
            sb_printf(err_buf, "HTTP %d", http_status);
            if (raw_err.len > 0) {
                sb_puts(err_buf, ": ");
                sb_putn(err_buf, raw_err.data, raw_err.len > 600 ? 600 : raw_err.len);
            }
        } else {
            sb_printf(err_buf, "curl error %d: %s", (int)last_res, curl_easy_strerror(last_res));
        }
    }

    sb_free(&sse.line);
    sb_free(&sse.event);
    sb_free(&sse.data);
    sb_free(&raw_err);
    return ok;
}
#endif /* PI_USE_LIBCURL */

static bool run_native_http_request(
    const char *method,
    const char *url,
    const char **headers,
    const char *body,
    bool sse_mode,
    HttpSseCallback sse_cb,
    StrBuf *resp_buf,
    void *userdata,
    size_t max_bytes,
    bool follow_redirects,
    char **redirect_url_out,
    bool *truncated_out,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    if (redirect_url_out) *redirect_url_out = NULL;
    if (truncated_out) *truncated_out = false;
    if (!g_sigpipe_ignored) {
        signal(SIGPIPE, SIG_IGN);
        g_sigpipe_ignored = true;
    }

    char host[256];
    char port[16];
    char host_hdr[280];
    const char *path = NULL;
    if (!parse_http_url(url, host, sizeof(host), port, sizeof(port), host_hdr, sizeof(host_hdr), &path)) {
        return run_curl_request(method, url, headers, body, sse_mode, sse_cb, resp_buf, userdata, max_bytes, follow_redirects, redirect_url_out, truncated_out, abort_flag, out_status, err_buf);
    }

    if (out_status) *out_status = 0;

    const char *eff_method = (method && method[0]) ? method : "POST";
    bool send_body = (strcmp(eff_method, "GET") != 0);
    size_t blen = (send_body && body) ? strlen(body) : 0;

    StrBuf req;
    sb_init(&req);
    sb_reserve(&req, 256 + blen);
    sb_printf(&req, "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: keep-alive\r\nAccept-Encoding: identity\r\n",
              eff_method, path, host_hdr);
    if (headers) {
        for (int i = 0; headers[i]; i++) {
            if (header_has_name(headers[i], "Host:") ||
                header_has_name(headers[i], "Content-Length:") ||
                header_has_name(headers[i], "Connection:")) {
                continue;
            }
            sb_puts(&req, headers[i]);
            sb_puts(&req, "\r\n");
        }
    }
    if (send_body) {
        sb_printf(&req, "Content-Length: %zu\r\n", blen);
    }
    sb_puts(&req, "\r\n");
    if (blen > 0) sb_putn(&req, body, blen);

    int fd = -1;
    bool reused = false;
    bool aborted = false;
    bool timed_out = false;
    StrBuf hdr_buf;
    sb_init(&hdr_buf);
    size_t hdr_end = 0;
    char buf[16384];

    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt == 0) {
            fd = ka_take(host, port);
            reused = (fd >= 0);
        } else {
            reused = false;
        }
        if (fd < 0) {
            fd = connect_tcp(host, port, err_buf);
            if (fd < 0) {
                sb_free(&req);
                sb_free(&hdr_buf);
                return false;
            }
        }

        if (!send_all_http(fd, req.data, req.len, abort_flag, &aborted, &timed_out)) {
            close(fd);
            fd = -1;
            if (reused && !aborted && !timed_out) continue;
            sb_free(&req);
            sb_free(&hdr_buf);
            if (timed_out && out_status) *out_status = 408;
            if (err_buf) sb_puts(err_buf, aborted ? "request aborted" : timed_out ? "HTTP idle timeout" : "socket write failed");
            return false;
        }

        sb_reset(&hdr_buf);
        hdr_end = 0;
        bool got_hdr = false;
        bool recv_failed = false;

        for (;;) {
            ssize_t n = recv_http(fd, buf, sizeof(buf), abort_flag, &aborted, &timed_out);
            if (n <= 0) {
                recv_failed = true;
                break;
            }
            sb_putn(&hdr_buf, buf, (size_t)n);
            const char *sep = strstr(hdr_buf.data, "\r\n\r\n");
            if (sep) {
                hdr_end = (size_t)(sep - hdr_buf.data) + 4;
                got_hdr = true;
                break;
            }
            if (hdr_buf.len > 65536) {
                recv_failed = true;
                break;
            }
        }

        if (got_hdr) break;

        close(fd);
        fd = -1;
        if (reused && !aborted && !timed_out && hdr_buf.len == 0) continue;
        sb_free(&req);
        sb_free(&hdr_buf);
        if (err_buf) {
            if (aborted) sb_puts(err_buf, "request aborted");
            else if (timed_out) {
                if (out_status) *out_status = 408;
                sb_puts(err_buf, "HTTP idle timeout");
            }
            else if (recv_failed) sb_puts(err_buf, "connection closed before response headers");
            else sb_puts(err_buf, "failed to read HTTP response headers");
        }
        return false;
    }
    sb_free(&req);

    /* Parse status line and response headers */
    bool is_http11 = false;
    int http_status = 0;
    bool has_content_len = false;
    size_t content_len = 0;
    bool is_chunked = false;
    bool conn_close = false;
    bool conn_keepalive = false;
    char *loc_url = NULL;

    char *hdr_end_ptr = hdr_buf.data + hdr_end;
    char saved_ch = *hdr_end_ptr;
    *hdr_end_ptr = '\0';

    char *line = hdr_buf.data;
    bool first_line = true;
    while (line && line < hdr_end_ptr) {
        char *rn = strstr(line, "\r\n");
        if (rn) *rn = '\0';
        if (first_line) {
            first_line = false;
            if (ascii_strncasecmp(line, "HTTP/1.1", 8) == 0) is_http11 = true;
            char *sp = strchr(line, ' ');
            if (sp) http_status = atoi(sp + 1);
        } else if (line[0]) {
            char *col = strchr(line, ':');
            if (col) {
                *col = '\0';
                char *val = col + 1;
                while (*val == ' ' || *val == '\t') val++;
                if (ascii_strncasecmp(line, "Content-Length", 14) == 0 && line[14] == '\0') {
                    char *ep = NULL;
                    unsigned long cl = strtoul(val, &ep, 10);
                    if (ep != val) {
                        has_content_len = true;
                        content_len = (size_t)cl;
                    }
                } else if (ascii_strncasecmp(line, "Transfer-Encoding", 17) == 0 && line[17] == '\0') {
                    if (ascii_contains_ci(val, "chunked")) is_chunked = true;
                } else if (ascii_strncasecmp(line, "Connection", 10) == 0 && line[10] == '\0') {
                    if (ascii_contains_ci(val, "close")) conn_close = true;
                    if (ascii_contains_ci(val, "keep-alive")) conn_keepalive = true;
                } else if (ascii_strncasecmp(line, "Location", 8) == 0 && line[8] == '\0') {
                    free(loc_url);
                    loc_url = pi_strdup(val);
                }
            }
        }
        line = rn ? (rn + 2) : NULL;
    }
    *hdr_end_ptr = saved_ch;

    if (out_status) *out_status = http_status;

    /* Return redirect target when caller validates hops manually, else fall back to curl. */
    if (http_status == 301 || http_status == 302 || http_status == 303 ||
        http_status == 307 || http_status == 308) {
        close(fd);
        sb_free(&hdr_buf);
        if (!follow_redirects) {
            if (redirect_url_out && loc_url) *redirect_url_out = loc_url;
            else free(loc_url);
            return true;
        }
        free(loc_url);
        return run_curl_request(method, url, headers, body, sse_mode, sse_cb, resp_buf, userdata, max_bytes, true, redirect_url_out, truncated_out, abort_flag, out_status, err_buf);
    }
    free(loc_url);

    bool keep_alive = (is_http11 && !conn_close) || (!is_http11 && conn_keepalive);

    SseState sse;
    memset(&sse, 0, sizeof(sse));
    sb_init(&sse.line);
    sb_init(&sse.event);
    sb_init(&sse.data);
    sse.cb = sse_cb;
    sse.userdata = userdata;

    StrBuf raw_err;
    sb_init(&raw_err);

    bool body_complete = false;
    bool chunk_err = false;
    bool hit_cap = false;
    ChunkDec cd;
    memset(&cd, 0, sizeof(cd));
    sb_init(&cd.line);

    const char *left_ptr = hdr_buf.data + hdr_end;
    size_t left_len = hdr_buf.len - hdr_end;

    if (http_status == 204 || http_status == 304) {
        body_complete = true;
    } else if (is_chunked) {
        if (left_len > 0) {
            body_complete = chunk_dec_feed(&cd, left_ptr, left_len, http_status, sse_mode, sse_cb, &sse, resp_buf, max_bytes, &hit_cap, truncated_out, &raw_err, &chunk_err);
        }
        while (!body_complete && !chunk_err && !hit_cap) {
            ssize_t n = recv_http(fd, buf, sizeof(buf), abort_flag, &aborted, &timed_out);
            if (n <= 0) break;
            body_complete = chunk_dec_feed(&cd, buf, (size_t)n, http_status, sse_mode, sse_cb, &sse, resp_buf, max_bytes, &hit_cap, truncated_out, &raw_err, &chunk_err);
        }
        if (hit_cap) { keep_alive = false; body_complete = true; }
    } else if (has_content_len) {
        size_t remaining = content_len;
        if (left_len > 0) {
            size_t take = (left_len < remaining) ? left_len : remaining;
            emit_body_slice(left_ptr, take, http_status, sse_mode, sse_cb, &sse, resp_buf, max_bytes, &hit_cap, truncated_out, &raw_err);
            remaining -= take;
        }
        while (remaining > 0 && !hit_cap) {
            size_t want = (remaining < sizeof(buf)) ? remaining : sizeof(buf);
            ssize_t n = recv_http(fd, buf, want, abort_flag, &aborted, &timed_out);
            if (n <= 0) break;
            emit_body_slice(buf, (size_t)n, http_status, sse_mode, sse_cb, &sse, resp_buf, max_bytes, &hit_cap, truncated_out, &raw_err);
            remaining -= (size_t)n;
        }
        if (hit_cap) { keep_alive = false; body_complete = true; }
        else body_complete = (remaining == 0);
    } else {
        keep_alive = false;
        if (left_len > 0) {
            emit_body_slice(left_ptr, left_len, http_status, sse_mode, sse_cb, &sse, resp_buf, max_bytes, &hit_cap, truncated_out, &raw_err);
        }
        while (!hit_cap) {
            ssize_t n = recv_http(fd, buf, sizeof(buf), abort_flag, &aborted, &timed_out);
            if (n == 0) {
                body_complete = true;
                break;
            }
            if (n < 0) break;
            emit_body_slice(buf, (size_t)n, http_status, sse_mode, sse_cb, &sse, resp_buf, max_bytes, &hit_cap, truncated_out, &raw_err);
        }
        if (hit_cap) body_complete = true;
    }

    sb_free(&cd.line);
    sb_free(&hdr_buf);

    if (sse_mode && sse_cb && http_status >= 200 && http_status < 300) {
        if (sse.line.len > 0) {
            sb_putc(&sse.line, '\0');
            sse_handle_line(&sse, sse.line.data);
        }
        sse_flush_event(&sse);
    }

    if (!aborted && !timed_out && keep_alive && body_complete && !chunk_err) {
        ka_store(fd, host, port);
    } else {
        close(fd);
    }

    if (timed_out && out_status) *out_status = 408;
    bool ok = !aborted && !timed_out && !chunk_err && body_complete && http_status >= 200 && http_status < 300;
    if (!ok && err_buf) {
        if (aborted) {
            sb_puts(err_buf, "request aborted");
        } else if (timed_out) {
            sb_puts(err_buf, "HTTP idle timeout");
        } else if (http_status >= 400) {
            sb_printf(err_buf, "HTTP %d", http_status);
            if (raw_err.len > 0) {
                sb_puts(err_buf, ": ");
                sb_putn(err_buf, raw_err.data, raw_err.len);
            }
        } else if (chunk_err) {
            sb_puts(err_buf, "malformed chunked HTTP response");
        } else if (!body_complete) {
            sb_puts(err_buf, "connection closed before complete HTTP response");
        } else {
            sb_printf(err_buf, "HTTP request failed (HTTP %d)", http_status);
        }
    }

    sb_free(&sse.line);
    sb_free(&sse.event);
    sb_free(&sse.data);
    sb_free(&raw_err);
    return ok;
}

static bool run_curl_request(
    const char *method,
    const char *url,
    const char **headers,
    const char *body,
    bool sse_mode,
    HttpSseCallback sse_cb,
    StrBuf *resp_buf,
    void *userdata,
    size_t max_bytes,
    bool follow_redirects,
    char **redirect_url_out,
    bool *truncated_out,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    if (out_status) *out_status = 0;
    if (redirect_url_out) *redirect_url_out = NULL;
    if (truncated_out) *truncated_out = false;

    bool need_body = !(method && (strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0));

    /* Keep credentials off disk by streaming curl config via stdin pipe (-K -). */
    StrBuf cfg_sb;
    build_curl_config_buf(url, headers, &cfg_sb);
    if (need_body) {
        /* Suppress curl's automatic "Expect: 100-continue" so >1 KB payloads never stall. */
        sb_puts(&cfg_sb, "header = \"Expect:\"\n");
    }

    char hdr_path[64];
    snprintf(hdr_path, sizeof(hdr_path), "/tmp/pi_hdr_XXXXXX");
    int hfd = mkstemp(hdr_path);
    if (hfd < 0) {
        sb_free(&cfg_sb);
        if (err_buf) sb_puts(err_buf, "failed to create temporary header dump file");
        return false;
    }
    fchmod(hfd, 0600);
    close(hfd);
    int hdr_slot = curl_tmp_register(hdr_path);

    char body_path[64] = {0};
    int body_slot = -1;
    if (need_body) {
        snprintf(body_path, sizeof(body_path), "/tmp/pi_body_XXXXXX");
        int bfd = mkstemp(body_path);
        if (bfd < 0) {
            sb_free(&cfg_sb);
            unlink(hdr_path);
            curl_tmp_unregister(hdr_slot);
            if (err_buf) sb_puts(err_buf, "failed to create temporary request body file");
            return false;
        }
        fchmod(bfd, 0600);
        body_slot = curl_tmp_register(body_path);
        size_t blen = body ? strlen(body) : 0;
        size_t off = 0;
        bool body_write_failed = false;
        while (off < blen) {
            ssize_t w = write(bfd, body + off, blen - off);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) {
                body_write_failed = true;
                break;
            }
            off += (size_t)w;
        }
        if (off != blen) body_write_failed = true;
        if (close(bfd) != 0) body_write_failed = true;
        if (body_write_failed) {
            unlink(hdr_path);
            curl_tmp_unregister(hdr_slot);
            unlink(body_path);
            curl_tmp_unregister(body_slot);
            sb_free(&cfg_sb);
            if (err_buf) sb_puts(err_buf, "failed to write complete request body");
            return false;
        }
    }

    int in_pipe[2];
    int out_pipe[2];
    int err_pipe[2];
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        sb_free(&cfg_sb);
        unlink(hdr_path); curl_tmp_unregister(hdr_slot);
        if (need_body) { unlink(body_path); curl_tmp_unregister(body_slot); }
        if (err_buf) sb_puts(err_buf, "pipe() failed");
        return false;
    }
    fcntl(in_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(in_pipe[1], F_SETFD, FD_CLOEXEC);
    fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(out_pipe[1], F_SETFD, FD_CLOEXEC);
    fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(err_pipe[1], F_SETFD, FD_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        sb_free(&cfg_sb);
        unlink(hdr_path); curl_tmp_unregister(hdr_slot);
        if (need_body) { unlink(body_path); curl_tmp_unregister(body_slot); }
        if (err_buf) sb_puts(err_buf, "fork() failed");
        return false;
    }

    if (pid == 0) {
        if (setsid() < 0) (void)setpgid(0, 0);
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);

        char data_arg[128];
        snprintf(data_arg, sizeof(data_arg), "@%s", body_path);

        char *argv[36];
        int argc = 0;
        argv[argc++] = (char *)"curl";
        argv[argc++] = (char *)"-sS";
        argv[argc++] = (char *)"--proto";
        argv[argc++] = (char *)"=http,https";
        argv[argc++] = (char *)"--proto-redir";
        argv[argc++] = (char *)"=http,https";
        if (follow_redirects) argv[argc++] = (char *)"-L";
        argv[argc++] = (char *)"--http2";
        argv[argc++] = (char *)"--happy-eyeballs-timeout-ms";
        argv[argc++] = (char *)"150";
        argv[argc++] = (char *)"--no-buffer";
        if (sse_mode) argv[argc++] = (char *)"-N";
        argv[argc++] = (char *)"--connect-timeout";
        argv[argc++] = (char *)"20";
        if (sse_mode) {
            /* Rely on idle speed-limit instead of hard 300s ceiling so long streams complete. */
            argv[argc++] = (char *)"--speed-limit";
            argv[argc++] = (char *)"1";
            argv[argc++] = (char *)"--speed-time";
            argv[argc++] = (char *)"180";
        } else {
            argv[argc++] = (char *)"--max-time";
            argv[argc++] = (char *)"300";
        }
        argv[argc++] = (char *)"-X";
        argv[argc++] = (char *)(method && method[0] ? method : "POST");
        argv[argc++] = (char *)"-K";
        argv[argc++] = (char *)"-";
        argv[argc++] = (char *)"-D";
        argv[argc++] = hdr_path;
        if (method && strcmp(method, "GET") != 0) {
            argv[argc++] = (char *)"--data-binary";
            argv[argc++] = data_arg;
        }
        argv[argc] = NULL;

        execvp("curl", argv);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[1]);

    fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
    fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

    SseState sse;
    memset(&sse, 0, sizeof(sse));
    sb_init(&sse.line);
    sb_init(&sse.event);
    sb_init(&sse.data);
    sse.cb = sse_cb;
    sse.userdata = userdata;

    StrBuf raw_out;
    sb_init(&raw_out);
    StrBuf curl_err;
    sb_init(&curl_err);

    bool in_open = true;
    size_t cfg_off = 0;
    bool out_open = true, err_open = true;
    bool aborted = false;
    bool hit_cap = false;
    int cached_http_status = 0;
    char buf[8192];

    while (in_open || out_open || err_open) {
        if (abort_flag && *abort_flag && !aborted) {
            kill(pid, SIGTERM);
            aborted = true;
            if (in_open) { close(in_pipe[1]); in_open = false; }
        }
        struct pollfd pfds[3];
        int nfds = 0;
        int in_idx = -1, out_idx = -1, err_idx = -1;
        if (in_open) {
            in_idx = nfds;
            pfds[nfds].fd = in_pipe[1];
            pfds[nfds].events = POLLOUT;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (out_open) {
            out_idx = nfds;
            pfds[nfds].fd = out_pipe[0];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        if (err_open) {
            err_idx = nfds;
            pfds[nfds].fd = err_pipe[0];
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
        }
        int pr = poll(pfds, (nfds_t)nfds, 50);
        pi_fire_poll_tick();
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (in_idx >= 0 && (pfds[in_idx].revents & (POLLOUT | POLLERR | POLLHUP))) {
            while (cfg_off < cfg_sb.len) {
                ssize_t w = write(in_pipe[1], cfg_sb.data + cfg_off, cfg_sb.len - cfg_off);
                if (w > 0) cfg_off += (size_t)w;
                else if (w < 0 && errno == EINTR) continue;
                else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                else { cfg_off = cfg_sb.len; break; }
            }
            if (cfg_off >= cfg_sb.len || (pfds[in_idx].revents & (POLLERR | POLLHUP))) {
                close(in_pipe[1]);
                in_open = false;
            }
        }
        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n;
            while ((n = read(out_pipe[0], buf, sizeof(buf))) > 0) {
                if (resp_buf) {
                    if (max_bytes > 0) {
                        size_t rem = (resp_buf->len < max_bytes) ? (max_bytes - resp_buf->len) : 0;
                        if ((size_t)n > rem) {
                            if (rem > 0) sb_putn(resp_buf, buf, rem);
                            hit_cap = true;
                            if (truncated_out) *truncated_out = true;
                            kill(pid, SIGTERM);
                            out_open = false;
                            break;
                        }
                    }
                    sb_putn(resp_buf, buf, (size_t)n);
                }
                /* Cap error excerpt buffer instead of double-buffering full multi-MB SSE stream. */
                if (raw_out.len < 4096) {
                    size_t take = 4096 - raw_out.len;
                    if (take > (size_t)n) take = (size_t)n;
                    sb_putn(&raw_out, buf, take);
                }
                if (sse_mode && sse_cb) {
                    if (cached_http_status == 0) {
                        cached_http_status = parse_http_status_from_headers(hdr_path);
                    }
                    if (cached_http_status == 0 || (cached_http_status >= 200 && cached_http_status < 300)) {
                        sse_feed(&sse, buf, (size_t)n);
                    }
                }
            }
            if (hit_cap || n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                out_open = false;
            }
        }
        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n;
            while ((n = read(err_pipe[0], buf, sizeof(buf))) > 0) {
                if (curl_err.len < 4096) {
                    size_t take = 4096 - curl_err.len;
                    if (take > (size_t)n) take = (size_t)n;
                    sb_putn(&curl_err, buf, take);
                }
            }
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                err_open = false;
            }
        }
    }

    if (in_open) close(in_pipe[1]);
    sb_free(&cfg_sb);

    if (sse_mode && sse_cb && sse.line.len > 0) {
        sb_putc(&sse.line, '\0');
        sse_handle_line(&sse, sse.line.data);
    }
    if (sse_mode && sse_cb) sse_flush_event(&sse);

    close(out_pipe[0]);
    close(err_pipe[0]);

    int wstatus = 0;
    waitpid(pid, &wstatus, 0);
    int exit_code = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1;
    int http_status = parse_http_status_from_headers(hdr_path);
    if (out_status) *out_status = http_status;

    bool is_redirect = (http_status == 301 || http_status == 302 || http_status == 303 ||
                        http_status == 307 || http_status == 308);
    if (!follow_redirects && is_redirect && redirect_url_out) {
        *redirect_url_out = parse_last_location_from_headers(hdr_path);
    }

    unlink(hdr_path); curl_tmp_unregister(hdr_slot);
    if (need_body) { unlink(body_path); curl_tmp_unregister(body_slot); }

    bool ok = !aborted && (
        (exit_code == 0 && http_status >= 200 && http_status < 300) ||
        (hit_cap && http_status >= 200 && http_status < 300) ||
        (!follow_redirects && exit_code == 0 && is_redirect)
    );
    if (!ok && err_buf) {
        if (aborted) {
            sb_puts(err_buf, "request aborted");
        } else if (http_status >= 400) {
            sb_printf(err_buf, "HTTP %d", http_status);
            if (raw_out.len > 0) {
                size_t show = raw_out.len > 600 ? 600 : raw_out.len;
                sb_puts(err_buf, ": ");
                sb_putn(err_buf, raw_out.data, show);
            }
        } else if (curl_err.len > 0) {
            sb_puts(err_buf, curl_err.data);
        } else if (exit_code == 127) {
            sb_puts(err_buf, "curl not found on PATH");
        } else {
            sb_printf(err_buf, "curl failed with exit code %d (HTTP %d)", exit_code, http_status);
        }
    }

    sb_free(&sse.line);
    sb_free(&sse.event);
    sb_free(&sse.data);
    sb_free(&raw_out);
    sb_free(&curl_err);
    return ok;
}

/* Central request router.
 *  - http:// URLs keep the native keep-alive pool untouched unless PI_HTTP_POOL_ALL=1.
 *  - https:// URLs (or everything when PI_HTTP_POOL_ALL=1) go through:
 *      PI_USE_LIBCURL (if compiled in) -> unix pool -> curl fallback (only when the
 *      pool socket is unavailable or connect() failed before anything was sent). */
static bool http_request_route(
    const char *method,
    const char *url,
    const char **headers,
    const char *body,
    bool sse_mode,
    HttpSseCallback sse_cb,
    StrBuf *resp_buf,
    void *userdata,
    size_t max_bytes,
    bool follow_redirects,
    char **redirect_url_out,
    bool *truncated_out,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    bool is_plain_http = url && ascii_strncasecmp(url, "http://", 7) == 0;
    const char *pool_all_env = getenv("PI_HTTP_POOL_ALL");
    bool pool_all = (pool_all_env && strcmp(pool_all_env, "1") == 0);

    if (is_plain_http && !pool_all) {
        return run_native_http_request(method, url, headers, body, sse_mode, sse_cb, resp_buf, userdata, max_bytes, follow_redirects, redirect_url_out, truncated_out, abort_flag, out_status, err_buf);
    }

    if (abort_flag && *abort_flag) {
        if (out_status) *out_status = 0;
        if (redirect_url_out) *redirect_url_out = NULL;
        if (truncated_out) *truncated_out = false;
        if (err_buf) sb_puts(err_buf, "request aborted");
        return false;
    }

#ifdef PI_USE_LIBCURL
    return run_libcurl_request(method, url, headers, body, sse_mode, sse_cb, resp_buf, userdata, max_bytes, follow_redirects, redirect_url_out, truncated_out, abort_flag, out_status, err_buf);
#else
    const char *sock_path = ensure_http_pool_sock();
    if (sock_path) {
        bool conn_failed = false;
        StrBuf pool_err;
        sb_init(&pool_err);
        bool ok = run_unix_pool_request(sock_path, method, url, headers, body, sse_mode, sse_cb, resp_buf, userdata, max_bytes, follow_redirects, redirect_url_out, truncated_out, abort_flag, out_status, &pool_err, &conn_failed);
        if (!conn_failed) {
            if (!ok && err_buf && pool_err.len > 0) sb_putn(err_buf, pool_err.data, pool_err.len);
            sb_free(&pool_err);
            return ok;
        }
        /* Pool socket unreachable before anything was sent: fall through to curl. */
        sb_free(&pool_err);
        if (out_status) *out_status = 0;
        if (redirect_url_out) *redirect_url_out = NULL;
        if (truncated_out) *truncated_out = false;
    }
    return run_curl_request(method, url, headers, body, sse_mode, sse_cb, resp_buf, userdata, max_bytes, follow_redirects, redirect_url_out, truncated_out, abort_flag, out_status, err_buf);
#endif
}

bool http_post_sse(
    const char *url,
    const char **headers,
    const char *body,
    HttpSseCallback sse_cb,
    void *userdata,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    return http_request_route("POST", url, headers, body, true, sse_cb, NULL, userdata, 0, true, NULL, NULL, abort_flag, out_status, err_buf);
}

bool http_post_json(
    const char *url,
    const char **headers,
    const char *body,
    StrBuf *resp_buf,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    return http_request_route("POST", url, headers, body, false, NULL, resp_buf, NULL, 0, true, NULL, NULL, abort_flag, out_status, err_buf);
}

bool http_post_form(
    const char *url,
    const char **headers,
    const char *form_body,
    StrBuf *resp_buf,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    return http_request_route("POST", url, headers, form_body, false, NULL, resp_buf, NULL, 0, true, NULL, NULL, abort_flag, out_status, err_buf);
}

bool http_get_json(
    const char *url,
    const char **headers,
    StrBuf *resp_buf,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    return http_request_route("GET", url, headers, NULL, false, NULL, resp_buf, NULL, 0, true, NULL, NULL, abort_flag, out_status, err_buf);
}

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
) {
    return http_request_route("GET", url, headers, NULL, false, NULL, resp_buf, NULL, max_bytes, follow_redirects, redirect_url_out, truncated_out, abort_flag, out_status, err_buf);
}
