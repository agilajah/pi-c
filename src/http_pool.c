/*
 * pi-http-pool -- standalone AF_UNIX HTTP/2 multiplexing daemon.
 *
 * Wire protocol (mirrors src/http.c exactly):
 *   client -> daemon:  one JSON line  {"method","url","headers":[...],"sse",
 *                      "follow_redirects","max_bytes","body_len"}\n
 *                      followed by exactly body_len raw bytes.
 *   daemon -> client:  one JSON line  {"status","location","error","truncated"}\n
 *                      followed by raw response body chunks streamed as they
 *                      arrive, then the connection is closed.
 *
 * Single threaded: poll() + curl_multi. All client socket I/O is
 * non-blocking, so a slow or hostile client can never stall the transfer of
 * any other client.
 */

#include "str.h"
#include "json.h"

#include <curl/curl.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#define POOL_MAX_CLIENTS 512
#define POOL_MAX_HOST_CONNS 16L
#define POOL_LISTEN_BACKLOG 128
#define POOL_POLL_MS 50
#define POOL_PARENT_CHECK_MS 2000
#define POOL_HDR_LINE_MAX 65536
#define POOL_READ_BUF 65536
#define POOL_OUTBUF_CAP ((size_t)64 * 1024 * 1024)
#define POOL_MEM_BODY_CAP ((size_t)4 * 1024 * 1024)

/* ------------------------------------------------------------------ */
/* globals                                                            */
/* ------------------------------------------------------------------ */

static volatile sig_atomic_t g_stop = 0;

typedef struct Client {
    int fd;
    bool dead;              /* reap at end of the iteration */
    bool closing;           /* request finished: drain outbuf, then close */
    bool eof;               /* peer shut down its write side */

    /* inbound request framing */
    StrBuf inbuf;
    bool head_parsed;
    bool have_body;
    size_t body_len;
    size_t body_need;       /* bytes still required for the body */

    /* request description */
    char *method;
    char *url;
    struct curl_slist *hdrs;
    bool sse;
    bool follow_redirects;
    size_t max_bytes;

    /* request body: memory buffer or unlinked temp file */
    char *body_mem;
    size_t body_mem_len;
    FILE *body_fp;
    size_t body_fp_len;

    /* curl plumbing */
    CURL *easy;
    bool handle_added;
    bool done;
    bool resp_header_sent;
    bool header_deferred;   /* line held back until truncated is final */
    bool truncated;
    bool aborted_by_cap;    /* write cb returned 0 on purpose (max_bytes) */
    size_t body_sent;       /* payload bytes queued for the client */
    long http_status;
    char *location;
    char errbuf[CURL_ERROR_SIZE];

    /* outbound queue */
    StrBuf outbuf;
    size_t out_off;
    bool write_failed;
} Client;

typedef struct Pool {
    int listen_fd;
    CURLM *multi;
    Client *clients[POOL_MAX_CLIENTS];
    size_t nclients;
    size_t nhandles;
    int64_t last_activity_ms;
    int64_t last_parent_check_ms;
    long parent_pid;
    long idle_timeout_s;
} Pool;

/* ------------------------------------------------------------------ */
/* small helpers                                                      */
/* ------------------------------------------------------------------ */

static int set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void strbuf_consume(StrBuf *sb, size_t n) {
    if (n == 0) return;
    if (n >= sb->len) {
        sb_reset(sb);
        return;
    }
    memmove(sb->data, sb->data + n, sb->len - n);
    sb->len -= n;
    sb->data[sb->len] = '\0';
}

static void client_compact_out(Client *c) {
    if (c->out_off == 0) return;
    if (c->out_off >= c->outbuf.len) {
        c->outbuf.len = 0;
        if (c->outbuf.data) c->outbuf.data[0] = '\0';
        c->out_off = 0;
        return;
    }
    size_t rem = c->outbuf.len - c->out_off;
    memmove(c->outbuf.data, c->outbuf.data + c->out_off, rem);
    c->outbuf.len = rem;
    c->outbuf.data[rem] = '\0';
    c->out_off = 0;
}

static void client_queue(Client *c, const char *data, size_t len) {
    if (len == 0 || !data) return;
    if (!c->outbuf.data) sb_init(&c->outbuf);
    sb_putn(&c->outbuf, data, len);
}

static size_t client_pending_out(const Client *c) {
    return c->outbuf.len > c->out_off ? c->outbuf.len - c->out_off : 0;
}

static void client_free(Client *c) {
    if (!c) return;
    if (c->easy) {
        curl_easy_cleanup(c->easy);
        c->easy = NULL;
    }
    if (c->hdrs) {
        curl_slist_free_all(c->hdrs);
        c->hdrs = NULL;
    }
    if (c->fd >= 0) {
        close(c->fd);
        c->fd = -1;
    }
    free(c->method);
    free(c->url);
    free(c->location);
    free(c->body_mem);
    if (c->body_fp) fclose(c->body_fp);
    sb_free(&c->inbuf);
    sb_free(&c->outbuf);
    free(c);
}

static void pool_remove_at(Pool *p, size_t idx) {
    Client *c = p->clients[idx];
    p->clients[idx] = p->clients[p->nclients - 1];
    p->clients[p->nclients - 1] = NULL;
    p->nclients--;
    client_free(c);
}

static void pool_reap(Pool *p) {
    for (size_t i = 0; i < p->nclients;) {
        Client *c = p->clients[i];
        if (!c->dead) {
            i++;
            continue;
        }
        if (c->easy && c->handle_added) {
            curl_multi_remove_handle(p->multi, c->easy);
            c->handle_added = false;
            if (p->nhandles > 0) p->nhandles--;
        }
        pool_remove_at(p, i);
    }
}

/* ------------------------------------------------------------------ */
/* response header line                                               */
/* ------------------------------------------------------------------ */

/* Build the response line into a fresh buffer. */
static void client_build_header(Client *c, StrBuf *sb) {
    sb_init(sb);
    sb_printf(sb, "{\"status\":%ld,\"location\":", c->http_status);
    json_write_escaped(sb, c->location ? c->location : "");
    sb_puts(sb, ",\"error\":");
    json_write_escaped(sb, c->errbuf[0] ? c->errbuf : "");
    sb_printf(sb, ",\"truncated\":%s}\n", c->truncated ? "true" : "false");
}

static void client_send_header(Client *c) {
    if (c->resp_header_sent) return;
    c->resp_header_sent = true;

    /* With max_bytes > 0 the "truncated" flag only becomes final once the
     * transfer is aborted, so the line is deferred until CURLMSG_DONE and
     * then prepended in front of the already-queued payload by
     * client_prepend_header(). */
    if (c->max_bytes > 0) {
        c->header_deferred = true;
        return;
    }

    StrBuf sb;
    client_build_header(c, &sb);
    if (sb.data) client_queue(c, sb.data, sb.len);
    sb_free(&sb);
}

/* Queue the response line at the head of the outbound stream (used when the
 * line had to be deferred past the payload, i.e. max_bytes transfers). */
static void client_prepend_header(Client *c) {
    StrBuf sb;
    client_build_header(c, &sb);
    if (sb.data) {
        size_t pending = client_pending_out(c);
        StrBuf merged;
        sb_init(&merged);
        sb_putn(&merged, sb.data, sb.len);
        if (pending > 0) sb_putn(&merged, c->outbuf.data + c->out_off, pending);
        sb_free(&c->outbuf);
        c->outbuf = merged;
        c->out_off = 0;
    }
    sb_free(&sb);
}

/* ------------------------------------------------------------------ */
/* curl callbacks                                                     */
/* ------------------------------------------------------------------ */

static size_t pool_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    Client *c = (Client *)userdata;
    size_t total = size * nmemb;
    if (total == 0) return 0;
    if (c->dead || c->write_failed) return 0;

    if (!c->resp_header_sent) client_send_header(c);

    if (c->max_bytes > 0) {
        /* c->body_sent counts only real payload bytes, never the header line */
        size_t room = (c->body_sent < c->max_bytes) ? (c->max_bytes - c->body_sent) : 0;
        if (total > room) {
            if (room > 0) {
                client_queue(c, ptr, room);
                c->body_sent += room;
            }
            c->truncated = true;
            c->aborted_by_cap = true;
            return 0; /* abort the transfer: cap reached */
        }
        c->body_sent += total;
    }

    client_queue(c, ptr, total);

    /* Refuse to buffer without bound for a client that never drains. */
    if (client_pending_out(c) > POOL_OUTBUF_CAP) {
        c->dead = true;
        return 0;
    }
    return total;
}

static size_t pool_header_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    Client *c = (Client *)userdata;
    size_t total = size * nmemb;
    if (total == 0) return 0;

    if (total >= 5 && strncasecmp(ptr, "HTTP/", 5) == 0) {
        const char *sp = (const char *)memchr(ptr, ' ', total);
        if (sp) c->http_status = strtol(sp + 1, NULL, 10);
        free(c->location);
        c->location = NULL;
        return total;
    }

    if (total >= 9 && strncasecmp(ptr, "Location:", 9) == 0) {
        const char *v = ptr + 9;
        size_t vlen = total - 9;
        while (vlen > 0 && (*v == ' ' || *v == '\t')) { v++; vlen--; }
        while (vlen > 0 && (v[vlen - 1] == '\r' || v[vlen - 1] == '\n' ||
                            v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) {
            vlen--;
        }
        if (!c->follow_redirects) {
            free(c->location);
            c->location = pi_strndup(v, vlen);
        }
    }
    return total;
}

static size_t pool_read_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    Client *c = (Client *)userdata;
    size_t want = size * nmemb;
    if (want == 0) return 0;
    if (!c->body_fp) return 0;
    size_t n = fread(ptr, 1, want, c->body_fp);
    return n;
}

static int pool_seek_cb(void *userdata, curl_off_t offset, int origin) {
    Client *c = (Client *)userdata;
    if (!c->body_fp) return CURL_SEEKFUNC_FAIL;
    int whence = SEEK_SET;
    if (origin == 1) whence = SEEK_CUR;
    else if (origin == 2) whence = SEEK_END;
    return fseek(c->body_fp, (long)offset, whence) == 0 ? CURL_SEEKFUNC_OK
                                                       : CURL_SEEKFUNC_FAIL;
}

/* ------------------------------------------------------------------ */
/* request head                                                       */
/* ------------------------------------------------------------------ */

typedef struct ReqHead {
    char *method;
    char *url;
    struct curl_slist *hdrs;
    bool sse;
    bool follow_redirects;
    size_t max_bytes;
    size_t body_len;
} ReqHead;

static bool reqhead_parse(const char *line, size_t len, ReqHead *out,
                          char *err, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    out->follow_redirects = true;

    char *copy = pi_strndup(line, len);
    if (!copy) {
        snprintf(err, err_cap, "out of memory");
        return false;
    }

    char perr[128];
    perr[0] = '\0';
    JsonVal *v = json_parse(copy, perr, sizeof(perr));
    free(copy);
    if (!v || v->type != JSON_OBJ) {
        snprintf(err, err_cap, "invalid request JSON: %s",
                 perr[0] ? perr : "expected object");
        if (v) json_free(v);
        return false;
    }

    const char *method = json_get_str(v, "method", "POST");
    const char *url = json_get_str(v, "url", NULL);
    if (!url || !url[0]) {
        snprintf(err, err_cap, "missing url");
        json_free(v);
        return false;
    }

    out->method = pi_strdup(method && method[0] ? method : "POST");
    out->url = pi_strdup(url);
    out->sse = json_get_bool(v, "sse", false);
    out->follow_redirects = json_get_bool(v, "follow_redirects", true);

    double mb = json_get_num(v, "max_bytes", 0);
    out->max_bytes = (mb > 0) ? (size_t)mb : 0;

    double bl = json_get_num(v, "body_len", 0);
    out->body_len = (bl > 0) ? (size_t)bl : 0;

    JsonVal *harr = json_obj_get(v, "headers");
    if (harr && harr->type == JSON_ARR) {
        size_t n = json_arr_len(harr);
        for (size_t i = 0; i < n; i++) {
            JsonVal *it = json_arr_get(harr, i);
            if (!it || it->type != JSON_STR || !it->str_val) continue;
            if (!it->str_val[0]) continue;
            out->hdrs = curl_slist_append(out->hdrs, it->str_val);
        }
    }

    json_free(v);
    return true;
}

/* ------------------------------------------------------------------ */
/* body accumulation                                                  */
/* ------------------------------------------------------------------ */

static bool client_body_append(Client *c, const char *data, size_t n) {
    if (n == 0) return true;

    if (!c->body_fp && c->body_mem_len + n <= POOL_MEM_BODY_CAP) {
        char *p = (char *)realloc(c->body_mem, c->body_mem_len + n);
        if (!p) return false;
        memcpy(p + c->body_mem_len, data, n);
        c->body_mem = p;
        c->body_mem_len += n;
        return true;
    }

    if (!c->body_fp) {
        c->body_fp = tmpfile();
        if (!c->body_fp) return false;
        if (c->body_mem_len > 0) {
            if (fwrite(c->body_mem, 1, c->body_mem_len, c->body_fp) != c->body_mem_len) {
                return false;
            }
            c->body_fp_len = c->body_mem_len;
            free(c->body_mem);
            c->body_mem = NULL;
            c->body_mem_len = 0;
        }
    }
    if (fwrite(data, 1, n, c->body_fp) != n) return false;
    c->body_fp_len += n;
    return true;
}

/* ------------------------------------------------------------------ */
/* request dispatch                                                   */
/* ------------------------------------------------------------------ */

static void client_fail(Client *c, const char *msg) {
    c->http_status = 0;
    snprintf(c->errbuf, sizeof(c->errbuf), "%s", msg ? msg : "error");
    if (!c->resp_header_sent) {
        c->resp_header_sent = true;
        StrBuf sb;
        client_build_header(c, &sb);
        if (sb.data) client_queue(c, sb.data, sb.len);
        sb_free(&sb);
    }
    c->closing = true;
}

static void pool_start_transfer(Pool *p, Client *c) {
    CURL *easy = curl_easy_init();
    if (!easy) {
        client_fail(c, "curl_easy_init failed");
        return;
    }
    c->easy = easy;
    c->errbuf[0] = '\0';

    bool is_get = (strcmp(c->method, "GET") == 0);
    bool is_head = (strcmp(c->method, "HEAD") == 0);
    bool send_body = !is_get && !is_head && c->body_len > 0;

    curl_easy_setopt(easy, CURLOPT_URL, c->url);
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
    curl_easy_setopt(easy, CURLOPT_PIPEWAIT, 1L);
    curl_easy_setopt(easy, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
#ifdef CURLOPT_PROTOCOLS_STR
    curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(easy, CURLOPT_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS, (long)(CURLPROTO_HTTP | CURLPROTO_HTTPS));
#endif
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, c->follow_redirects ? 1L : 0L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 20L);
    if (c->sse) {
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, 180L);
    } else {
        curl_easy_setopt(easy, CURLOPT_TIMEOUT, 300L);
    }
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, c->errbuf);
    curl_easy_setopt(easy, CURLOPT_PRIVATE, c);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, pool_write_cb);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, c);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, pool_header_cb);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, c);

    /* Custom headers plus "Expect:" for body-bearing methods so curl never
     * stalls waiting for 100-continue on payloads larger than 1 KB. */
    if (!is_get && !is_head) {
        struct curl_slist *eh = curl_slist_append(NULL, "Expect:");
        if (eh) {
            if (c->hdrs) {
                struct curl_slist *tail = c->hdrs;
                while (tail->next) tail = tail->next;
                tail->next = eh;
            } else {
                c->hdrs = eh;
            }
        }
    }
    if (c->hdrs) curl_easy_setopt(easy, CURLOPT_HTTPHEADER, c->hdrs);

    if (!is_get) curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, c->method);

    if (send_body) {
        if (c->body_fp) {
            fflush(c->body_fp);
            rewind(c->body_fp);
            curl_easy_setopt(easy, CURLOPT_READFUNCTION, pool_read_cb);
            curl_easy_setopt(easy, CURLOPT_READDATA, c);
            curl_easy_setopt(easy, CURLOPT_SEEKFUNCTION, pool_seek_cb);
            curl_easy_setopt(easy, CURLOPT_SEEKDATA, c);
            curl_easy_setopt(easy, CURLOPT_UPLOAD, 1L);
            curl_easy_setopt(easy, CURLOPT_INFILESIZE_LARGE,
                             (curl_off_t)c->body_fp_len);
            curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, c->method);
        } else {
            curl_easy_setopt(easy, CURLOPT_POSTFIELDS,
                             c->body_mem ? c->body_mem : "");
            curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
                             (curl_off_t)c->body_mem_len);
            if (strcmp(c->method, "POST") != 0) {
                curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, c->method);
            }
        }
    }

    curl_multi_add_handle(p->multi, easy);
    c->handle_added = true;
    p->nhandles++;
    p->last_activity_ms = pi_now_ms();
}

/* ------------------------------------------------------------------ */
/* client socket I/O                                                  */
/* ------------------------------------------------------------------ */

static bool client_flush_out(Client *c) {
    while (c->out_off < c->outbuf.len) {
        ssize_t n = write(c->fd, c->outbuf.data + c->out_off,
                          c->outbuf.len - c->out_off);
        if (n > 0) {
            c->out_off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
        return false; /* EPIPE / ECONNRESET: client is gone */
    }
    client_compact_out(c);
    return true;
}

static void pool_abort_transfer(Pool *p, Client *c) {
    if (c->easy && c->handle_added) {
        curl_multi_remove_handle(p->multi, c->easy);
        c->handle_added = false;
        if (p->nhandles > 0) p->nhandles--;
    }
    c->write_failed = true;
    c->dead = true;
}

/* Consume everything readable from the client socket. */
static void client_read_available(Pool *p, Client *c) {
    char buf[POOL_READ_BUF];

    for (;;) {
        ssize_t n = read(c->fd, buf, sizeof(buf));
        if (n > 0) {
            if (!c->inbuf.data) sb_init(&c->inbuf);
            sb_putn(&c->inbuf, buf, (size_t)n);
            p->last_activity_ms = pi_now_ms();
            continue;
        }
        if (n == 0) {
            c->eof = true;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        c->dead = true;
        return;
    }

    /* 1. request head line */
    if (!c->head_parsed) {
        if (c->inbuf.len == 0) {
            if (c->eof) c->dead = true;
            return;
        }
        const char *nl = (const char *)memchr(c->inbuf.data, '\n', c->inbuf.len);
        if (!nl) {
            if (c->inbuf.len > (size_t)POOL_HDR_LINE_MAX || c->eof) c->dead = true;
            return;
        }
        size_t line_len = (size_t)(nl - c->inbuf.data);

        ReqHead rh;
        char err[256];
        err[0] = '\0';
        if (!reqhead_parse(c->inbuf.data, line_len, &rh, err, sizeof(err))) {
            client_fail(c, err);
            c->head_parsed = true;
            c->have_body = true;
            c->body_need = 0;
            strbuf_consume(&c->inbuf, line_len + 1);
            /* stop reading: we only need to deliver the error line */
            return;
        }
        c->method = rh.method;
        c->url = rh.url;
        c->hdrs = rh.hdrs;
        c->sse = rh.sse;
        c->follow_redirects = rh.follow_redirects;
        c->max_bytes = rh.max_bytes;
        c->body_len = rh.body_len;
        c->body_need = rh.body_len;
        c->head_parsed = true;
        c->have_body = (rh.body_len == 0);
        strbuf_consume(&c->inbuf, line_len + 1);
    }

    if (c->closing) return;

    /* 2. request body bytes */
    while (!c->have_body && c->inbuf.len > 0) {
        size_t take = c->inbuf.len < c->body_need ? c->inbuf.len : c->body_need;
        if (!client_body_append(c, c->inbuf.data, take)) {
            client_fail(c, "out of memory buffering request body");
            c->have_body = true;
            c->body_need = 0;
            strbuf_consume(&c->inbuf, c->inbuf.len);
            return;
        }
        c->body_need -= take;
        strbuf_consume(&c->inbuf, take);
        if (c->body_need == 0) c->have_body = true;
    }

    if (!c->have_body && c->eof) {
        /* peer disappeared mid-body */
        c->dead = true;
        return;
    }

    if (c->head_parsed && c->have_body && !c->easy && !c->closing && !c->done) {
        pool_start_transfer(p, c);
    }
}

/* ------------------------------------------------------------------ */
/* accept                                                             */
/* ------------------------------------------------------------------ */

static void pool_accept(Pool *p) {
    for (;;) {
        int fd = accept(p->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) continue;
            return; /* EAGAIN or hard failure */
        }
        if (p->nclients >= POOL_MAX_CLIENTS) {
            static const char busy[] =
                "{\"status\":0,\"location\":\"\",\"error\":\"pool full\","
                "\"truncated\":false}\n";
            ssize_t ignored = write(fd, busy, sizeof(busy) - 1);
            (void)ignored;
            close(fd);
            continue;
        }
        if (set_nonblock(fd) != 0) {
            close(fd);
            continue;
        }
        Client *c = (Client *)calloc(1, sizeof(*c));
        if (!c) {
            close(fd);
            continue;
        }
        c->fd = fd;
        c->follow_redirects = true;
        sb_init(&c->inbuf);
        sb_init(&c->outbuf);
        p->clients[p->nclients++] = c;
        p->last_activity_ms = pi_now_ms();
    }
}

/* ------------------------------------------------------------------ */
/* main-loop pieces                                                   */
/* ------------------------------------------------------------------ */

static void pool_drain_curl(Pool *p) {
    CURLMsg *msg;
    int pending = 0;
    while ((msg = curl_multi_info_read(p->multi, &pending)) != NULL) {
        if (msg->msg != CURLMSG_DONE) continue;
        CURL *easy = msg->easy_handle;
        Client *c = NULL;
        curl_easy_getinfo(easy, CURLINFO_PRIVATE, (char **)&c);
        if (p->nhandles > 0) p->nhandles--;
        if (c) {
            c->handle_added = false;
            c->done = true;
            curl_multi_remove_handle(p->multi, easy);
            if (c->aborted_by_cap) {
                /* Returning 0 from the write callback is how max_bytes stops
                 * the transfer; libcurl reports that as CURLE_WRITE_ERROR,
                 * which is not a real error for the client. */
                c->errbuf[0] = '\0';
            }
            /* Always emit the response line here: it is the only point where
             * status, location, error and truncated are all final. */
            if (!c->resp_header_sent) {
                c->resp_header_sent = true;
                StrBuf hb;
                client_build_header(c, &hb);
                if (hb.data) client_queue(c, hb.data, hb.len);
                sb_free(&hb);
            } else if (c->header_deferred) {
                client_prepend_header(c);
            }
            c->closing = true;
        }
        curl_easy_cleanup(easy);
        if (c) c->easy = NULL;
    }
}

static void pool_check_parent(Pool *p, int64_t now) {
    if (p->parent_pid <= 0) return;
    if (now - p->last_parent_check_ms < POOL_PARENT_CHECK_MS) return;
    p->last_parent_check_ms = now;
    if (kill((pid_t)p->parent_pid, 0) != 0 && errno == ESRCH) g_stop = 1;
}

static void pool_idle_check(Pool *p, int64_t now) {
    if (p->idle_timeout_s <= 0) return;
    if (p->nclients > 0 || p->nhandles > 0) return;
    if (now - p->last_activity_ms >= p->idle_timeout_s * 1000) g_stop = 1;
}

static void usage(const char *argv0) {
    fprintf(stderr,
            "usage: %s --socket <path> [--idle-timeout <sec>] [--parent-pid <pid>]\n",
            argv0);
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv) {
    const char *sock_path = NULL;
    long idle_timeout = 120;
    long parent_pid = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--idle-timeout") == 0 && i + 1 < argc) {
            const char *s = argv[++i];
            char *ep = NULL;
            long v = strtol(s, &ep, 10);
            if (ep != s && v > 0) idle_timeout = v;
        } else if (strcmp(argv[i], "--parent-pid") == 0 && i + 1 < argc) {
            const char *s = argv[++i];
            char *ep = NULL;
            long v = strtol(s, &ep, 10);
            if (ep != s && v > 0) parent_pid = v;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "pi-http-pool: unknown argument '%s'\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    if (!sock_path || !sock_path[0]) {
        fprintf(stderr, "pi-http-pool: --socket is required\n");
        usage(argv[0]);
        return 2;
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "pi-http-pool: socket path too long\n");
        return 1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        fprintf(stderr, "pi-http-pool: socket(): %s\n", strerror(errno));
        return 1;
    }
    unlink(sock_path);
    if (bind(listen_fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
        fprintf(stderr, "pi-http-pool: bind(%s): %s\n", sock_path, strerror(errno));
        close(listen_fd);
        return 1;
    }
    chmod(sock_path, 0600);
    if (set_nonblock(listen_fd) != 0) {
        fprintf(stderr, "pi-http-pool: fcntl(): %s\n", strerror(errno));
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }
    if (listen(listen_fd, POOL_LISTEN_BACKLOG) != 0) {
        fprintf(stderr, "pi-http-pool: listen(): %s\n", strerror(errno));
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }

    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
        fprintf(stderr, "pi-http-pool: curl_global_init failed\n");
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }

    Pool pool;
    memset(&pool, 0, sizeof(pool));
    pool.listen_fd = listen_fd;
    pool.parent_pid = parent_pid;
    pool.idle_timeout_s = idle_timeout;
    pool.multi = curl_multi_init();
    if (!pool.multi) {
        fprintf(stderr, "pi-http-pool: curl_multi_init failed\n");
        curl_global_cleanup();
        close(listen_fd);
        unlink(sock_path);
        return 1;
    }
    curl_multi_setopt(pool.multi, CURLMOPT_PIPELINING, (long)CURLPIPE_MULTIPLEX);
    curl_multi_setopt(pool.multi, CURLMOPT_MAX_HOST_CONNECTIONS, POOL_MAX_HOST_CONNS);

    pool.last_activity_ms = pi_now_ms();
    pool.last_parent_check_ms = pool.last_activity_ms;

    int rc = 0;

    while (!g_stop) {
        int running = 0;
        curl_multi_perform(pool.multi, &running);
        pool_drain_curl(&pool);

        /* flush queued response data; drop clients that stopped draining */
        for (size_t i = 0; i < pool.nclients; i++) {
            Client *c = pool.clients[i];
            if (c->dead) continue;
            if (client_pending_out(c) > 0 && !client_flush_out(c)) {
                pool_abort_transfer(&pool, c);
                continue;
            }
            if (c->closing && client_pending_out(c) == 0) c->dead = true;
        }
        pool_reap(&pool);

        int64_t now = pi_now_ms();
        pool_check_parent(&pool, now);
        pool_idle_check(&pool, now);
        if (g_stop) break;

        /* build the poll set: listener + every client that needs attention */
        size_t cap = 1 + pool.nclients;
        struct pollfd *pfds = (struct pollfd *)calloc(cap, sizeof(*pfds));
        Client **pcl = (Client **)calloc(cap, sizeof(*pcl));
        if (!pfds || !pcl) {
            free(pfds);
            free(pcl);
            rc = 1;
            break;
        }
        nfds_t nfds = 1;
        pfds[0].fd = pool.listen_fd;
        pfds[0].events = POLLIN;

        for (size_t i = 0; i < pool.nclients; i++) {
            Client *c = pool.clients[i];
            if (c->dead || c->fd < 0) continue;
            short ev = 0;
            if (!c->closing && (!c->head_parsed || !c->have_body)) ev |= POLLIN;
            if (client_pending_out(c) > 0) ev |= POLLOUT;
            if (ev == 0) continue;
            pfds[nfds].fd = c->fd;
            pfds[nfds].events = ev;
            pfds[nfds].revents = 0;
            pcl[nfds] = c;
            nfds++;
        }

        int timeout_ms = POOL_POLL_MS;
        long curl_timeout = -1;
        if (curl_multi_timeout(pool.multi, &curl_timeout) == CURLM_OK &&
            curl_timeout >= 0 && curl_timeout < timeout_ms) {
            timeout_ms = (int)curl_timeout;
        }

        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0) {
            int e = errno;
            free(pfds);
            free(pcl);
            if (e == EINTR) continue;
            fprintf(stderr, "pi-http-pool: poll(): %s\n", strerror(e));
            rc = 1;
            break;
        }

        if (pfds[0].revents & POLLIN) pool_accept(&pool);

        for (nfds_t i = 1; i < nfds; i++) {
            Client *c = pcl[i];
            if (!c || c->dead) continue;
            short re = pfds[i].revents;
            if (re & POLLIN) client_read_available(&pool, c);
            if (c->dead) continue;
            if ((re & (POLLERR | POLLNVAL)) && client_pending_out(c) == 0) {
                /* hard socket error and nothing left to deliver */
                c->dead = true;
                continue;
            }
            if (re & POLLOUT) {
                if (!client_flush_out(c)) {
                    pool_abort_transfer(&pool, c);
                    continue;
                }
                if (c->closing && client_pending_out(c) == 0) c->dead = true;
            }
            if ((re & POLLHUP) && c->eof && client_pending_out(c) == 0) {
                /* peer closed and the queued response has been flushed */
                c->dead = true;
            }
        }

        free(pfds);
        free(pcl);
        pool_reap(&pool);
    }

    /* --- shutdown ------------------------------------------------- */
    for (size_t i = 0; i < pool.nclients; i++) {
        Client *c = pool.clients[i];
        if (!c) continue;
        if (c->easy && c->handle_added) {
            curl_multi_remove_handle(pool.multi, c->easy);
            c->handle_added = false;
        }
        if (c->easy) {
            curl_easy_cleanup(c->easy);
            c->easy = NULL;
        }
        client_free(c);
        pool.clients[i] = NULL;
    }
    pool.nclients = 0;

    curl_multi_cleanup(pool.multi);
    curl_global_cleanup();
    close(listen_fd);
    unlink(sock_path);
    return rc;
}
