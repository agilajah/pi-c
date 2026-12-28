#include "http.h"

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
#include <sys/wait.h>
#include <unistd.h>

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

static void write_curl_cfg_escaped(FILE *f, const char *s) {
    for (const char *p = s; *p; p++) {
        if (*p == '\\' || *p == '"') {
            fputc('\\', f);
            fputc(*p, f);
        } else if (*p == '\n' || *p == '\r') {
            continue;
        } else {
            fputc(*p, f);
        }
    }
}

static bool make_curl_config(const char *url, const char **headers, char *path_out, size_t path_cap) {
    snprintf(path_out, path_cap, "/tmp/pi_curl_XXXXXX");
    int fd = mkstemp(path_out);
    if (fd < 0) return false;
    fchmod(fd, 0600);
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        close(fd);
        unlink(path_out);
        return false;
    }
    fprintf(f, "url = \"");
    write_curl_cfg_escaped(f, url);
    fprintf(f, "\"\n");
    if (headers) {
        for (int i = 0; headers[i]; i++) {
            fprintf(f, "header = \"");
            write_curl_cfg_escaped(f, headers[i]);
            fprintf(f, "\"\n");
        }
    }
    fclose(f);
    return true;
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

static bool send_all_http(int fd, const char *data, size_t len, volatile sig_atomic_t *abort_flag, bool *aborted_out) {
    size_t sent = 0;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    while (sent < len) {
        if (abort_flag && *abort_flag) {
            if (aborted_out) *aborted_out = true;
            return false;
        }
        ssize_t n = send(fd, data + sent, len - sent, flags);
        if (n > 0) {
            sent += (size_t)n;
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

static ssize_t recv_http(int fd, char *buf, size_t cap, volatile sig_atomic_t *abort_flag, bool *aborted_out) {
    for (;;) {
        if (abort_flag && *abort_flag) {
            if (aborted_out) *aborted_out = true;
            return -2;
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
    StrBuf *raw_err
) {
    if (len == 0) return;
    if (resp_buf) sb_putn(resp_buf, data, len);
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
    StrBuf *raw_err,
    bool *err_out
) {
    size_t i = 0;
    while (i < len && cd->phase != CH_DONE) {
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
            emit_body_slice(buf + i, take, http_status, sse_mode, sse_cb, sse, resp_buf, raw_err);
            i += take;
            cd->rem -= take;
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
    StrBuf *resp_headers_out,
    void *userdata,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
);

static bool run_native_http_request(
    const char *method,
    const char *url,
    const char **headers,
    const char *body,
    bool sse_mode,
    HttpSseCallback sse_cb,
    StrBuf *resp_buf,
    void *userdata,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    if (!g_sigpipe_ignored) {
        signal(SIGPIPE, SIG_IGN);
        g_sigpipe_ignored = true;
    }

    char host[256];
    char port[16];
    char host_hdr[280];
    const char *path = NULL;
    if (!parse_http_url(url, host, sizeof(host), port, sizeof(port), host_hdr, sizeof(host_hdr), &path)) {
        return run_curl_request(method, url, headers, body, sse_mode, sse_cb, resp_buf, NULL, userdata, abort_flag, out_status, err_buf);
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

        if (!send_all_http(fd, req.data, req.len, abort_flag, &aborted)) {
            close(fd);
            fd = -1;
            if (reused && !aborted) continue;
            sb_free(&req);
            sb_free(&hdr_buf);
            if (err_buf) sb_puts(err_buf, aborted ? "request aborted" : "socket write failed");
            return false;
        }

        sb_reset(&hdr_buf);
        hdr_end = 0;
        bool got_hdr = false;
        bool recv_failed = false;

        for (;;) {
            ssize_t n = recv_http(fd, buf, sizeof(buf), abort_flag, &aborted);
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
        if (reused && !aborted && hdr_buf.len == 0) continue;
        sb_free(&req);
        sb_free(&hdr_buf);
        if (err_buf) {
            if (aborted) sb_puts(err_buf, "request aborted");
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
                }
            }
        }
        line = rn ? (rn + 2) : NULL;
    }
    *hdr_end_ptr = saved_ch;

    if (out_status) *out_status = http_status;

    /* Fall back to curl on redirects so HTTPS or multi-hop redirects work seamlessly. */
    if (http_status == 301 || http_status == 302 || http_status == 303 ||
        http_status == 307 || http_status == 308) {
        close(fd);
        sb_free(&hdr_buf);
        return run_curl_request(method, url, headers, body, sse_mode, sse_cb, resp_buf, NULL, userdata, abort_flag, out_status, err_buf);
    }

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
    ChunkDec cd;
    memset(&cd, 0, sizeof(cd));
    sb_init(&cd.line);

    const char *left_ptr = hdr_buf.data + hdr_end;
    size_t left_len = hdr_buf.len - hdr_end;

    if (http_status == 204 || http_status == 304) {
        body_complete = true;
    } else if (is_chunked) {
        if (left_len > 0) {
            body_complete = chunk_dec_feed(&cd, left_ptr, left_len, http_status, sse_mode, sse_cb, &sse, resp_buf, &raw_err, &chunk_err);
        }
        while (!body_complete && !chunk_err) {
            ssize_t n = recv_http(fd, buf, sizeof(buf), abort_flag, &aborted);
            if (n <= 0) break;
            body_complete = chunk_dec_feed(&cd, buf, (size_t)n, http_status, sse_mode, sse_cb, &sse, resp_buf, &raw_err, &chunk_err);
        }
    } else if (has_content_len) {
        size_t remaining = content_len;
        if (left_len > 0) {
            size_t take = (left_len < remaining) ? left_len : remaining;
            emit_body_slice(left_ptr, take, http_status, sse_mode, sse_cb, &sse, resp_buf, &raw_err);
            remaining -= take;
        }
        while (remaining > 0) {
            size_t want = (remaining < sizeof(buf)) ? remaining : sizeof(buf);
            ssize_t n = recv_http(fd, buf, want, abort_flag, &aborted);
            if (n <= 0) break;
            emit_body_slice(buf, (size_t)n, http_status, sse_mode, sse_cb, &sse, resp_buf, &raw_err);
            remaining -= (size_t)n;
        }
        body_complete = (remaining == 0);
    } else {
        keep_alive = false;
        if (left_len > 0) {
            emit_body_slice(left_ptr, left_len, http_status, sse_mode, sse_cb, &sse, resp_buf, &raw_err);
        }
        for (;;) {
            ssize_t n = recv_http(fd, buf, sizeof(buf), abort_flag, &aborted);
            if (n == 0) {
                body_complete = true;
                break;
            }
            if (n < 0) break;
            emit_body_slice(buf, (size_t)n, http_status, sse_mode, sse_cb, &sse, resp_buf, &raw_err);
        }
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

    if (!aborted && keep_alive && body_complete && !chunk_err) {
        ka_store(fd, host, port);
    } else {
        close(fd);
    }

    bool ok = !aborted && !chunk_err && body_complete && http_status >= 200 && http_status < 300;
    if (!ok && err_buf) {
        if (aborted) {
            sb_puts(err_buf, "request aborted");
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
    StrBuf *resp_headers_out,
    void *userdata,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    if (out_status) *out_status = 0;

    char cfg_path[64];
    if (!make_curl_config(url, headers, cfg_path, sizeof(cfg_path))) {
        if (err_buf) sb_puts(err_buf, "failed to create temporary curl config");
        return false;
    }
    char hdr_path[64];
    snprintf(hdr_path, sizeof(hdr_path), "/tmp/pi_hdr_XXXXXX");
    int hfd = mkstemp(hdr_path);
    if (hfd < 0) {
        unlink(cfg_path);
        if (err_buf) sb_puts(err_buf, "failed to create temporary header dump file");
        return false;
    }
    fchmod(hfd, 0600);
    close(hfd);

    char body_path[64];
    snprintf(body_path, sizeof(body_path), "/tmp/pi_body_XXXXXX");
    int bfd = mkstemp(body_path);
    if (bfd < 0) {
        unlink(cfg_path);
        unlink(hdr_path);
        if (err_buf) sb_puts(err_buf, "failed to create temporary request body file");
        return false;
    }
    fchmod(bfd, 0600);
    size_t blen = body ? strlen(body) : 0;
    size_t off = 0;
    while (off < blen) {
        ssize_t w = write(bfd, body + off, blen - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(bfd);

    int out_pipe[2];
    int err_pipe[2];
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        unlink(cfg_path);
        unlink(hdr_path);
        unlink(body_path);
        if (err_buf) sb_puts(err_buf, "pipe() failed");
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        unlink(cfg_path); unlink(hdr_path); unlink(body_path);
        if (err_buf) sb_puts(err_buf, "fork() failed");
        return false;
    }

    if (pid == 0) {
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);

        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }

        char data_arg[128];
        snprintf(data_arg, sizeof(data_arg), "@%s", body_path);

        char *argv[20];
        int argc = 0;
        argv[argc++] = (char *)"curl";
        argv[argc++] = (char *)"-sS";
        argv[argc++] = (char *)"--http2";
        argv[argc++] = (char *)"--happy-eyeballs-timeout-ms";
        argv[argc++] = (char *)"150";
        argv[argc++] = (char *)"--no-buffer";
        if (sse_mode) argv[argc++] = (char *)"-N";
        argv[argc++] = (char *)"--connect-timeout";
        argv[argc++] = (char *)"20";
        argv[argc++] = (char *)"--max-time";
        argv[argc++] = (char *)"300";
        argv[argc++] = (char *)"-X";
        argv[argc++] = (char *)(method && method[0] ? method : "POST");
        argv[argc++] = (char *)"-K";
        argv[argc++] = cfg_path;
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

    close(out_pipe[1]);
    close(err_pipe[1]);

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

    bool out_open = true, err_open = true;
    bool aborted = false;
    int cached_http_status = 0;
    char buf[8192];

    while (out_open || err_open) {
        if (abort_flag && *abort_flag && !aborted) {
            kill(pid, SIGTERM);
            aborted = true;
        }
        struct pollfd pfds[2];
        int nfds = 0;
        int out_idx = -1, err_idx = -1;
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
        if (out_idx >= 0 && (pfds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n;
            while ((n = read(out_pipe[0], buf, sizeof(buf))) > 0) {
                if (resp_buf) sb_putn(resp_buf, buf, (size_t)n);
                sb_putn(&raw_out, buf, (size_t)n);
                if (sse_mode && sse_cb) {
                    /* Cache HTTP status once headers arrive instead of re-reading hdr_path per chunk. */
                    if (cached_http_status == 0) {
                        cached_http_status = parse_http_status_from_headers(hdr_path);
                    }
                    if (cached_http_status == 0 || (cached_http_status >= 200 && cached_http_status < 300)) {
                        sse_feed(&sse, buf, (size_t)n);
                    }
                }
            }
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                out_open = false;
            }
        }
        if (err_idx >= 0 && (pfds[err_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n;
            while ((n = read(err_pipe[0], buf, sizeof(buf))) > 0) {
                sb_putn(&curl_err, buf, (size_t)n);
            }
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                err_open = false;
            }
        }
    }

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
    if (resp_headers_out) {
        size_t hlen = 0;
        char *hraw = pi_read_file(hdr_path, &hlen);
        if (hraw && hlen > 0) sb_putn(resp_headers_out, hraw, hlen);
        free(hraw);
    }

    unlink(cfg_path);
    unlink(hdr_path);
    unlink(body_path);

    bool ok = !aborted && exit_code == 0 && http_status >= 200 && http_status < 300;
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
    if (url && ascii_strncasecmp(url, "http://", 7) == 0) {
        return run_native_http_request("POST", url, headers, body, true, sse_cb, NULL, userdata, abort_flag, out_status, err_buf);
    }
    return run_curl_request("POST", url, headers, body, true, sse_cb, NULL, NULL, userdata, abort_flag, out_status, err_buf);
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
    if (url && ascii_strncasecmp(url, "http://", 7) == 0) {
        return run_native_http_request("POST", url, headers, body, false, NULL, resp_buf, NULL, abort_flag, out_status, err_buf);
    }
    return run_curl_request("POST", url, headers, body, false, NULL, resp_buf, NULL, NULL, abort_flag, out_status, err_buf);
}

bool http_post_form_ex(
    const char *url,
    const char **headers,
    const char *form_body,
    StrBuf *resp_buf,
    StrBuf *resp_headers_out,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    if (url && ascii_strncasecmp(url, "http://", 7) == 0 && !resp_headers_out) {
        return run_native_http_request("POST", url, headers, form_body, false, NULL, resp_buf, NULL, abort_flag, out_status, err_buf);
    }
    return run_curl_request("POST", url, headers, form_body, false, NULL, resp_buf, resp_headers_out, NULL, abort_flag, out_status, err_buf);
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
    return http_post_form_ex(url, headers, form_body, resp_buf, NULL, abort_flag, out_status, err_buf);
}

bool http_get_json(
    const char *url,
    const char **headers,
    StrBuf *resp_buf,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    if (url && ascii_strncasecmp(url, "http://", 7) == 0) {
        return run_native_http_request("GET", url, headers, NULL, false, NULL, resp_buf, NULL, abort_flag, out_status, err_buf);
    }
    return run_curl_request("GET", url, headers, NULL, false, NULL, resp_buf, NULL, NULL, abort_flag, out_status, err_buf);
}
