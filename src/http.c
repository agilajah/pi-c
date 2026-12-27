#include "http.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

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
    for (size_t i = 0; i < n; i++) {
        char c = buf[i];
        if (c == '\n') {
            sb_putc(&st->line, '\0');
            if (st->line.data) sse_handle_line(st, st->line.data);
            sb_reset(&st->line);
        } else {
            sb_putc(&st->line, c);
        }
    }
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
    return run_curl_request("POST", url, headers, body, true, sse_cb, NULL, userdata, abort_flag, out_status, err_buf);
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
    return run_curl_request("POST", url, headers, body, false, NULL, resp_buf, NULL, abort_flag, out_status, err_buf);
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
    return run_curl_request("POST", url, headers, form_body, false, NULL, resp_buf, NULL, abort_flag, out_status, err_buf);
}

bool http_get_json(
    const char *url,
    const char **headers,
    StrBuf *resp_buf,
    volatile sig_atomic_t *abort_flag,
    int *out_status,
    StrBuf *err_buf
) {
    return run_curl_request("GET", url, headers, NULL, false, NULL, resp_buf, NULL, abort_flag, out_status, err_buf);
}
