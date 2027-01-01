#include "subagent.h"
#include "agent.h"
#include "json.h"
#include "settings.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define PI_MAX_SUBAGENT_DEPTH 3
#define PI_MAX_PARALLEL_SUBAGENTS 512
#define PI_DEFAULT_CONCURRENT_SUBAGENTS 8
#define PI_MAX_CONCURRENT_SUBAGENTS 128
#define PI_SUBAGENT_DEFAULT_TIMEOUT_MS 300000
#define PI_SUBAGENT_CAP_MAX (512 * 1024)
#define PI_SUBAGENT_BATCH_CAP_DEFAULT 4096
/* Auto-scaled inline cap for large batches: total inline budget split across workers. */
#define PI_SUBAGENT_BATCH_TOTAL_CAP 65536
#define PI_SUBAGENT_BATCH_PER_MIN 512
#define PI_SUBAGENT_BATCH_PER_MIN_LARGE 256
#define PI_SUBAGENT_BATCH_LARGE_N 128
#define PI_SUBAGENT_BATCH_PER_MAX 4096
/* 2-layer map-reduce: squad size bounds for map_reduce topology. */
#define PI_MAPREDUCE_SQUAD_MIN 2
#define PI_MAPREDUCE_SQUAD_MAX 64
#define PI_MAPREDUCE_SQUAD_DEFAULT 16
#define PI_MAPREDUCE_DEFAULT_REDUCE_PROMPT \
    "You are a squad lead. You are given summaries (and spill paths to full raw " \
    "outputs) from a group of worker subagents. Synthesize them into one crisp, " \
    "deduplicated report: keep concrete findings, file paths, errors, and open " \
    "questions. Do not call tools unless you must read a spill file."
/* Tool profile used when a task declares write_paths but no explicit tools. */
#define PI_WRITE_SCOPE_DEFAULT_TOOLS "read,edit,write,grep,find,ls"

/* ---------- write_paths scope helpers ---------- */

static void free_write_paths(char **wp, size_t n) {
    if (!wp) return;
    for (size_t i = 0; i < n; i++) free(wp[i]);
    free(wp);
}

/* Normalize a resolved path: drop trailing slashes except for root "/". */
static void strip_trailing_slashes(char *p) {
    if (!p) return;
    size_t l = strlen(p);
    while (l > 1 && p[l - 1] == '/') p[--l] = '\0';
}

/* True when a and b are equal or one is a parent-directory prefix of the other. */
static bool paths_overlap(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a), lb = strlen(b);
    if (la == lb) return strcmp(a, b) == 0;
    const char *shorter = la < lb ? a : b;
    const char *longer = la < lb ? b : a;
    size_t ls = la < lb ? la : lb;
    if (strncmp(longer, shorter, ls) != 0) return false;
    if (shorter[ls - 1] == '/') return true; /* shorter is "/" */
    return longer[ls] == '/';
}

static char *build_write_scope_env(char **wp, size_t count) {
    if (!wp || count == 0) return NULL;
    StrBuf sb;
    sb_init(&sb);
    for (size_t i = 0; i < count; i++) {
        if (!wp[i] || !wp[i][0]) continue;
        if (sb.len > 0) sb_putc(&sb, '\n');
        sb_puts(&sb, wp[i]);
    }
    if (sb.len == 0) {
        sb_free(&sb);
        return NULL;
    }
    return sb_take(&sb);
}

/* ---------- output spill helpers ---------- */

static void sanitize_role_component(const char *role, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return;
    if (!role || !role[0]) role = "worker";
    size_t j = 0;
    for (const char *p = role; *p && j + 1 < out_cap; p++) {
        unsigned char c = (unsigned char)*p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out[j++] = (char)c;
        } else {
            out[j++] = '_';
        }
    }
    out[j] = '\0';
}

/* Lazily create a private (0700) spill directory for this batch. */
static bool ensure_spill_dir(char *spill_dir, size_t cap) {
    if (!spill_dir || cap < 8) return false;
    if (spill_dir[0]) return true;
    char tmpl[] = "/tmp/pi_sub_XXXXXX";
    if (!mkdtemp(tmpl)) return false;
    (void)chmod(tmpl, 0700);
    snprintf(spill_dir, cap, "%s", tmpl);
    return true;
}

/* Write the full worker output to <spill_dir>/<idx+1>_<safe_role>.txt and return
 * a truncated inline copy with a pointer to the spill file appended. */
static char *spill_and_truncate(const char *text, size_t per_cap, size_t idx, const char *role, char *spill_dir, size_t spill_cap) {
    size_t total = text ? strlen(text) : 0;
    if (!ensure_spill_dir(spill_dir, spill_cap)) {
        StrBuf out;
        sb_init(&out);
        sb_putn(&out, text ? text : "", per_cap < total ? per_cap : total);
        sb_puts(&out, "\n[output truncated]");
        return sb_take(&out);
    }
    char safe_role[64];
    sanitize_role_component(role, safe_role, sizeof(safe_role));
    char path[512];
    snprintf(path, sizeof(path), "%s/%zu_%.40s.txt", spill_dir, idx + 1, safe_role);
    bool wrote = pi_write_file(path, text ? text : "", total);

    StrBuf out;
    sb_init(&out);
    sb_putn(&out, text ? text : "", per_cap < total ? per_cap : total);
    if (wrote) {
        sb_printf(&out, "\n[truncated; full output (%zu bytes) saved to %s]", total, path);
    } else {
        sb_printf(&out, "\n[truncated; full output (%zu bytes) could not be saved]", total);
    }
    return sb_take(&out);
}

/* Effective squad size for 2-layer map-reduce: explicit squad_size wins (clamped
 * 2..64), else topology == "map_reduce" defaults to 16, else 0 (flat batch). */
static size_t resolve_eff_squad_size(const JsonVal *args) {
    int sq = (int)json_get_num(args, "squad_size", 0);
    if (sq > 0) {
        if (sq < PI_MAPREDUCE_SQUAD_MIN) sq = PI_MAPREDUCE_SQUAD_MIN;
        if (sq > PI_MAPREDUCE_SQUAD_MAX) sq = PI_MAPREDUCE_SQUAD_MAX;
        return (size_t)sq;
    }
    const char *topo = json_get_str(args, "topology", NULL);
    if (topo && pi_strcasecmp(topo, "map_reduce") == 0) return PI_MAPREDUCE_SQUAD_DEFAULT;
    return 0;
}

/* Build the reduce prompt for squad lead `squad_idx` covering worker indices
 * [start, start + count). Includes worker summaries, ok/err flags, and the
 * spill path for each worker's full raw output when it was written. */
static char *build_squad_lead_task(
    const char *reduce_prompt,
    size_t squad_idx,
    size_t squad_count,
    size_t start,
    size_t count,
    size_t n,
    char **roles,
    char **results,
    bool *oks,
    char *spill_dir
) {
    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, "[squad lead #%zu/%zu] workers #%zu..#%zu of %zu\n",
        squad_idx + 1, squad_count, start + 1, start + count, n);
    sb_puts(&sb, reduce_prompt && reduce_prompt[0] ? reduce_prompt : PI_MAPREDUCE_DEFAULT_REDUCE_PROMPT);
    sb_puts(&sb, "\nAll worker outputs are included below. Synthesize directly in one concise response without calling extra tools unless explicitly enabled.\n\n");
    for (size_t k = 0; k < count; k++) {
        size_t i = start + k;
        const char *role = (roles && roles[i] && roles[i][0]) ? roles[i] : "worker";
        sb_printf(&sb, "=== worker #%zu (%s) [%s] ===\n",
            i + 1, role, (oks && oks[i]) ? "ok" : "err");
        sb_puts(&sb, (results && results[i]) ? results[i] : "(no output)");
        if (spill_dir && spill_dir[0]) {
            char safe_role[64];
            sanitize_role_component(role, safe_role, sizeof(safe_role));
            sb_printf(&sb, "\n[full raw output: %s/%zu_%.40s.txt]", spill_dir, i + 1, safe_role);
        }
        sb_puts(&sb, "\n\n");
    }
    return sb_take(&sb);
}

static size_t resolve_subagent_concurrency(const JsonVal *args) {
    int c = (int)json_get_num(args, "concurrency", 0);
    if (c <= 0) {
        const char *env = getenv("PI_SUBAGENT_CONCURRENCY");
        if (env && env[0]) c = atoi(env);
    }
    if (c <= 0) c = PI_DEFAULT_CONCURRENT_SUBAGENTS;
    if (c < 1) c = 1;
    if (c > PI_MAX_CONCURRENT_SUBAGENTS) c = PI_MAX_CONCURRENT_SUBAGENTS;
    return (size_t)c;
}

static bool str_has_nonspace(const char *s) {
    if (!s) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p > ' ') return true;
    }
    return false;
}

static bool is_transient_subagent_err(const char *msg) {
    if (!msg || !msg[0]) return false;
    return strstr(msg, "429") != NULL ||
           strstr(msg, "500") != NULL ||
           strstr(msg, "502") != NULL ||
           strstr(msg, "503") != NULL ||
           strstr(msg, "504") != NULL ||
           strstr(msg, "529") != NULL ||
           strstr(msg, "timeout") != NULL ||
           strstr(msg, "connection") != NULL;
}

static bool parent_aborted(const PiAgent *parent) {
    return parent && (parent->abort_flag || (parent->abort_ptr && *parent->abort_ptr));
}

static void emit_subagent_progress(
    PiAgent *parent,
    size_t done,
    size_t total,
    size_t active,
    size_t ok_count,
    size_t err_count,
    const char *role,
    bool last_ok,
    int64_t elapsed_ms,
    const PiSubagentStats *stats
) {
    if (!parent) return;
    const char *rname = (role && role[0]) ? role : "worker";
    if (parent->verbose) {
        if (stats && (stats->ttft_ms > 0 || stats->tok_per_sec > 0.0)) {
            fprintf(stderr, "[subagent %zu/%zu ok=%zu err=%zu active=%zu] %s %s (%lldms ttft=%lldms %.0f tok/s)\n",
                done, total, ok_count, err_count, active, rname, last_ok ? "ok" : "err",
                (long long)elapsed_ms, (long long)stats->ttft_ms, stats->tok_per_sec);
        } else {
            fprintf(stderr, "[subagent %zu/%zu ok=%zu err=%zu active=%zu] %s %s (%lldms)\n",
                done, total, ok_count, err_count, active, rname, last_ok ? "ok" : "err", (long long)elapsed_ms);
        }
    }
    if (parent->active_events && parent->active_events->on_subagent_progress) {
        parent->active_events->on_subagent_progress(
            done, total, active, ok_count, err_count, rname, last_ok, elapsed_ms, stats,
            parent->active_events->userdata
        );
    }
    if (pi_js_ext_has_listener(&parent->js_ext, "tool_execution_update")) {
        char buf[256];
        snprintf(buf, sizeof(buf), "[subagent %zu/%zu ok=%zu err=%zu active=%zu] %s %s (%lldms)",
            done, total, ok_count, err_count, active, rname, last_ok ? "ok" : "err", (long long)elapsed_ms);
        pi_js_ext_fire_tool_execution_update(&parent->js_ext, "", "subagent", buf);
    }
}

void pi_subagent_log_init(PiSubagentLog *log) {
    memset(log, 0, sizeof(*log));
}

void pi_subagent_log_free(PiSubagentLog *log) {
    if (!log) return;
    for (size_t i = 0; i < log->count; i++) {
        free(log->items[i].role);
        free(log->items[i].task_preview);
    }
    memset(log, 0, sizeof(*log));
}

void pi_subagent_log_add_ex(PiSubagentLog *log, const char *role, const char *task, bool ok, int64_t elapsed_ms, const PiSubagentStats *stats) {
    if (!log) return;
    if (log->count >= 128) {
        free(log->items[0].role);
        free(log->items[0].task_preview);
        memmove(&log->items[0], &log->items[1], 127 * sizeof(PiSubagentRecord));
        log->count = 127;
    }
    PiSubagentRecord *r = &log->items[log->count++];
    memset(r, 0, sizeof(*r));
    r->role = pi_strdup(role && role[0] ? role : "worker");
    size_t tl = task ? strlen(task) : 0;
    if (tl > 64) tl = 64;
    r->task_preview = task ? pi_strndup(task, tl) : pi_strdup("");
    r->ok = ok;
    r->elapsed_ms = elapsed_ms;
    if (stats) r->stats = *stats;
}

void pi_subagent_log_add(PiSubagentLog *log, const char *role, const char *task, bool ok, int64_t elapsed_ms) {
    pi_subagent_log_add_ex(log, role, task, ok, elapsed_ms, NULL);
}

char *pi_subagent_format_log(const PiSubagentLog *log) {
    StrBuf sb;
    sb_init(&sb);
    if (!log || log->count == 0) {
        sb_puts(&sb, "No subagent runs yet in this session.");
        return sb_take(&sb);
    }
    sb_printf(&sb, "Subagent runs (%zu):\n", log->count);
    for (size_t i = 0; i < log->count; i++) {
        const PiSubagentRecord *r = &log->items[i];
        sb_printf(&sb, "  - [%s] %s (%lld ms",
            r->ok ? "ok" : "err", r->role, (long long)r->elapsed_ms);
        if (r->stats.ttft_ms > 0) sb_printf(&sb, " · ttft %lld ms", (long long)r->stats.ttft_ms);
        if (r->stats.tok_per_sec > 0.0) sb_printf(&sb, " · %.0f tok/s", r->stats.tok_per_sec);
        if (r->stats.input_tokens > 0 || r->stats.output_tokens > 0) {
            sb_printf(&sb, " · ↑%lld ↓%lld", (long long)r->stats.input_tokens, (long long)r->stats.output_tokens);
        }
        if (r->stats.cache_read_tokens > 0) {
            sb_printf(&sb, " · R%lld", (long long)r->stats.cache_read_tokens);
        }
        if (r->stats.cost_usd > 0.0) {
            sb_printf(&sb, " · $%.4f", r->stats.cost_usd);
        }
        sb_printf(&sb, "): %s\n", r->task_preview);
    }
    return sb_take(&sb);
}

static bool model_has_thinking_suffix(const char *spec) {
    if (!spec || !spec[0]) return false;
    const char *colon = strrchr(spec, ':');
    if (!colon || colon == spec) return false;
    PiThinkingLevel tmp;
    return pi_parse_thinking(colon + 1, &tmp);
}

static char *build_preflight_from_json(PiAgent *parent, const char *eff_cwd, JsonVal *preload_files, JsonVal *context_symbols) {
    StrBuf sb;
    sb_init(&sb);
    size_t pf_bytes = 0;
    size_t pn = (preload_files && preload_files->type == JSON_ARR) ? json_arr_len(preload_files) : 0;
    if (pn > 8) pn = 8;
    for (size_t i = 0; i < pn && pf_bytes < 16384; i++) {
        JsonVal *el = json_arr_get(preload_files, i);
        const char *rel = NULL;
        int offset = 1;
        int limit = 200;
        if (el && el->type == JSON_STR) {
            rel = el->str_val;
        } else if (el && el->type == JSON_OBJ) {
            rel = json_get_str(el, "path", NULL);
            offset = (int)json_get_num(el, "offset", 1);
            limit = (int)json_get_num(el, "limit", 200);
        }
        if (!rel || !rel[0]) continue;
        if (offset < 1) offset = 1;
        if (limit < 1) limit = 1;
        if (limit > 500) limit = 500;
        char *full = pi_path_resolve(eff_cwd, rel);
        if (!full || !pi_file_exists(full) || pi_is_dir(full)) {
            free(full);
            continue;
        }
        size_t flen = 0;
        char *content = pi_read_file(full, &flen);
        free(full);
        if (!content) continue;
        StrBuf slice; sb_init(&slice);
        int line_no = 1;
        int end_line = offset + limit - 1;
        const char *p = content;
        while (*p && line_no <= end_line && slice.len < 8192) {
            const char *nl = strchr(p, '\n');
            size_t ll = nl ? (size_t)(nl - p) : strlen(p);
            if (line_no >= offset) {
                sb_printf(&slice, "%d: ", line_no);
                sb_putn(&slice, p, ll);
                sb_putc(&slice, '\n');
            }
            if (!nl) break;
            p = nl + 1;
            line_no++;
        }
        free(content);
        if (slice.len > 0) {
            sb_printf(&sb, "<preload path=\"%s\" lines=\"%d..%d\">\n%s</preload>\n",
                rel, offset, line_no, slice.data);
            pf_bytes += slice.len;
        }
        sb_free(&slice);
    }

    size_t sym_bytes = 0;
    size_t sn = (context_symbols && context_symbols->type == JSON_ARR) ? json_arr_len(context_symbols) : 0;
    if (sn > 12) sn = 12;
    for (size_t i = 0; i < sn && sym_bytes < 8192; i++) {
        JsonVal *el = json_arr_get(context_symbols, i);
        if (!el || el->type != JSON_STR || !el->str_val || !el->str_val[0]) continue;
        const char *sym = el->str_val;
        StrBuf qargs; sb_init(&qargs);
        sb_puts(&qargs, "{\"symbol\":");
        json_write_escaped(&qargs, sym);
        sb_putc(&qargs, '}');
        bool serr = false;
        char *prev_cwd = parent->cwd;
        char *eff_copy = pi_strdup(eff_cwd);
        parent->cwd = eff_copy;
        char *def = pi_agent_exec_tool(parent, "lsp_definition", qargs.data, &serr);
        parent->cwd = prev_cwd;
        free(eff_copy);
        sb_free(&qargs);
        if (!serr && def && def[0]) {
            size_t dl = strlen(def);
            if (dl > 1200) dl = 1200;
            sb_printf(&sb, "<symbol name=\"%s\">\n", sym);
            sb_putn(&sb, def, dl);
            if (dl > 0 && def[dl - 1] != '\n') sb_putc(&sb, '\n');
            sb_puts(&sb, "</symbol>\n");
            sym_bytes += dl;
        }
        free(def);
    }

    if (sb.len == 0) {
        sb_free(&sb);
        return NULL;
    }
    sb_putc(&sb, '\n');
    return sb_take(&sb);
}

char *pi_subagent_build_preflight_context(struct PiAgent *parent, const char *eff_cwd, const char *args_json) {
    if (!parent || !args_json || !args_json[0]) return NULL;
    char jerr[64];
    JsonVal *a = json_parse(args_json, jerr, sizeof(jerr));
    if (!a) return NULL;
    const char *use_cwd = (eff_cwd && eff_cwd[0]) ? eff_cwd : pi_agent_effective_cwd(parent);
    char *out = build_preflight_from_json(parent, use_cwd,
        json_obj_get(a, "preload_files"),
        json_obj_get(a, "context_symbols"));
    json_free(a);
    return out;
}

static uint64_t subagent_fnv1a(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h;
}

static int acquire_cargo_lock(const char *cwd) {
    char resolved[PATH_MAX];
    const char *base = realpath(cwd ? cwd : ".", resolved);
    if (!base) base = cwd ? cwd : ".";
    uint64_t h = subagent_fnv1a(base);
    char lpath[128];
    snprintf(lpath, sizeof(lpath), "/tmp/pi_cargo_lock_%016llx.lock", (unsigned long long)h);
    int fd = open(lpath, O_CREAT | O_RDWR, 0600);
    if (fd < 0) return -1;
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;
    while (fcntl(fd, F_SETLKW, &fl) != 0) {
        if (errno != EINTR) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

static void release_cargo_lock(int fd) {
    if (fd < 0) return;
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_UNLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 0;
    (void)fcntl(fd, F_SETLK, &fl);
    close(fd);
}

static void err_files_add_unique(char **out_paths, size_t *count, size_t max_paths, const char *raw, size_t len) {
    if (*count >= max_paths || !raw || len == 0) return;
    while (len > 0 && isspace((unsigned char)*raw)) { raw++; len--; }
    while (len > 0 && isspace((unsigned char)raw[len - 1])) len--;
    if (len >= 2 && raw[0] == '.' && raw[1] == '/') { raw += 2; len -= 2; }
    if (len == 0 || len >= PATH_MAX) return;
    if (memchr(raw, ' ', len) != NULL || memchr(raw, '\t', len) != NULL) return;
    if (len >= 7 && (strncmp(raw, "http://", 7) == 0 || strncmp(raw, "https://", 8) == 0)) return;
    for (size_t i = 0; i < *count; i++) {
        if (strlen(out_paths[i]) == len && strncmp(out_paths[i], raw, len) == 0) return;
    }
    out_paths[*count] = pi_strndup(raw, len);
    if (out_paths[*count]) (*count)++;
}

size_t pi_subagent_parse_error_files(const char *output, char **out_paths, size_t max_paths) {
    if (!output || !out_paths || max_paths == 0) return 0;
    size_t count = 0;
    const char *p = output;
    while (*p && count < max_paths) {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p) : strlen(p);
        const char *line = p;
        size_t orig_llen = llen;
        p = nl ? nl + 1 : p + llen;

        if (llen > 0 && line[llen - 1] == '\r') llen--;
        const char *trim = line;
        size_t tlen = llen;
        while (tlen > 0 && (*trim == ' ' || *trim == '\t')) { trim++; tlen--; }
        if (tlen < 4) continue;

        /* 1. rustc / Cargo: "  --> path/to/file.rs:12:5" */
        if (tlen > 4 && strncmp(trim, "--> ", 4) == 0) {
            const char *path_start = trim + 4;
            size_t rem = tlen - 4;
            const char *colon = (const char *)memchr(path_start, ':', rem);
            if (colon && colon > path_start) {
                const char *dig = colon + 1;
                if (dig < trim + tlen && isdigit((unsigned char)*dig)) {
                    err_files_add_unique(out_paths, &count, max_paths, path_start, (size_t)(colon - path_start));
                    continue;
                }
            }
        }

        /* 2. TypeScript (tsc): "path/to/file.ts(10,4): error TS..." */
        {
            const char *lp = (const char *)memchr(trim, '(', tlen);
            if (lp && lp > trim) {
                size_t plen = (size_t)(lp - trim);
                const char *dot = NULL;
                for (size_t k = 0; k < plen; k++) {
                    if (trim[k] == '.') dot = trim + k;
                }
                if (dot && memchr(trim, ' ', plen) == NULL) {
                    const char *q = lp + 1;
                    const char *end = trim + tlen;
                    const char *r1 = q;
                    while (q < end && isdigit((unsigned char)*q)) q++;
                    if (q > r1 && q < end && *q == ',') {
                        q++;
                        const char *c1 = q;
                        while (q < end && isdigit((unsigned char)*q)) q++;
                        if (q > c1 && q + 1 < end && q[0] == ')' && q[1] == ':') {
                            err_files_add_unique(out_paths, &count, max_paths, trim, plen);
                            continue;
                        }
                    }
                }
            }
        }

        /* 3. clang / gcc / Go: "path/to/file.c:18:5: error: ..." (or "fatal error:") */
        {
            char lbuf[1024];
            size_t cpy = tlen < sizeof(lbuf) - 1 ? tlen : sizeof(lbuf) - 1;
            memcpy(lbuf, trim, cpy);
            lbuf[cpy] = '\0';
            if (strstr(lbuf, ": error:") != NULL || strstr(lbuf, ": fatal error:") != NULL) {
                const char *c1 = strchr(lbuf, ':');
                if (c1 && c1 > lbuf && isdigit((unsigned char)c1[1])) {
                    size_t plen = (size_t)(c1 - lbuf);
                    const char *dot = NULL;
                    for (size_t k = 0; k < plen; k++) {
                        if (lbuf[k] == '.') dot = lbuf + k;
                    }
                    if (dot && memchr(lbuf, ' ', plen) == NULL) {
                        err_files_add_unique(out_paths, &count, max_paths, lbuf, plen);
                        continue;
                    }
                }
            }
        }
        (void)orig_llen;
    }
    return count;
}

static bool error_path_matches_scope(const char *eff_cwd, const char *err_path, const char *scope_path) {
    if (!err_path || !scope_path || !err_path[0] || !scope_path[0]) return false;
    if (strcmp(err_path, scope_path) == 0) return true;
    size_t el = strlen(err_path), sl = strlen(scope_path);
    if (el > sl && err_path[el - sl - 1] == '/' && strcmp(err_path + el - sl, scope_path) == 0) return true;
    if (sl > el && scope_path[sl - el - 1] == '/' && strcmp(scope_path + sl - el, err_path) == 0) return true;
    /* Check prefix if scope_path is a directory. */
    if (el > sl && strncmp(err_path, scope_path, sl) == 0 && (scope_path[sl - 1] == '/' || err_path[sl] == '/')) return true;
    char *ep_abs = pi_path_resolve(eff_cwd ? eff_cwd : ".", err_path);
    char *sp_abs = pi_path_resolve(eff_cwd ? eff_cwd : ".", scope_path);
    bool match = false;
    if (ep_abs && sp_abs) {
        char ep_r[PATH_MAX], sp_r[PATH_MAX];
        const char *er = realpath(ep_abs, ep_r) ? ep_r : ep_abs;
        const char *sr = realpath(sp_abs, sp_r) ? sp_r : sp_abs;
        size_t erl = strlen(er), srl = strlen(sr);
        if (strcmp(er, sr) == 0) match = true;
        else if (erl > srl && strncmp(er, sr, srl) == 0 && (sr[srl - 1] == '/' || er[srl] == '/')) match = true;
    }
    free(ep_abs);
    free(sp_abs);
    return match;
}

bool pi_subagent_run_verify_cmd(const char *cwd, const char *verify_cmd, StrBuf *out_buf) {
    if (!verify_cmd || !verify_cmd[0]) return true;
    int lock_fd = -1;
    if (strstr(verify_cmd, "cargo") != NULL) {
        lock_fd = acquire_cargo_lock(cwd ? cwd : ".");
    }
    StrBuf vargs; sb_init(&vargs);
    sb_puts(&vargs, "{\"command\":");
    json_write_escaped(&vargs, verify_cmd);
    sb_puts(&vargs, ",\"timeout_ms\":60000}");
    bool verr = false;
    char *vres = pi_tool_bash(cwd ? cwd : ".", vargs.data, NULL, &verr);
    sb_free(&vargs);
    if (lock_fd >= 0) release_cargo_lock(lock_fd);
    if (out_buf && vres && vres[0]) {
        sb_puts(out_buf, vres);
    }
    free(vres);
    return !verr;
}

static char *run_single_subagent_ex(
    PiAgent *parent,
    const char *task,
    const char *role,
    const char *provider_opt,
    const char *model_opt,
    const char *thinking_opt,
    const char *tools_opt,
    int max_turns,
    int timeout_ms,
    const char *salvage_path,
    const char *verify_cmd,
    int verify_retries,
    PiSubagentStats *stats_out,
    bool *is_error
) {
    if (is_error) *is_error = false;
    if (stats_out) memset(stats_out, 0, sizeof(*stats_out));
    if (max_turns < 1) max_turns = 15;
    if (max_turns > 30) max_turns = 30;

    PiAgent child;
    const PiModelInfo *use_model = parent->model;
    PiModelInfo custom_m;
    PiThinkingLevel tl = parent->thinking;
    bool explicit_think = model_has_thinking_suffix(model_opt);
    if ((provider_opt && provider_opt[0]) || (model_opt && model_opt[0])) {
        char merr[128] = {0};
        const PiModelInfo *resolved = pi_resolve_model(provider_opt, model_opt, NULL, &tl, &custom_m, merr, sizeof(merr));
        if (!resolved) {
            if (is_error) *is_error = true;
            StrBuf em;
            sb_init(&em);
            sb_printf(&em, "subagent model resolution failed: %s", merr[0] ? merr : "unknown model");
            return sb_take(&em);
        }
        use_model = resolved;
    }

    if (use_model && use_model->provider) {
        char hreason[128] = {0};
        const char *hst = pi_provider_health_status(use_model->provider, hreason, sizeof(hreason));
        if (hst && strcmp(hst, "auth_failed") == 0) {
            if (is_error) *is_error = true;
            StrBuf em;
            sb_init(&em);
            sb_printf(&em, "provider '%s' previously returned HTTP 401/403 authentication error (%s); refresh credentials or choose another provider",
                use_model->provider, hreason[0] ? hreason : "auth_failed");
            return sb_take(&em);
        }
    }

    if (thinking_opt && thinking_opt[0]) {
        if (!pi_parse_thinking(thinking_opt, &tl)) {
            if (is_error) *is_error = true;
            StrBuf em;
            sb_init(&em);
            sb_printf(&em, "invalid subagent thinking level '%s' (expected off|minimal|low|medium|high|xhigh)", thinking_opt);
            return sb_take(&em);
        }
        explicit_think = true;
    }
    if (!explicit_think && use_model && use_model->id && strstr(use_model->id, "ultrafast") != NULL) {
        tl = PI_THINK_OFF;
    }

    const char *eff_cwd = pi_agent_effective_cwd(parent);
    bool same_provider = (parent->model && use_model && strcmp(parent->model->provider, use_model->provider) == 0);
    pi_agent_init(&child, eff_cwd, use_model, same_provider ? parent->api_key : NULL, tl, false, false);
    if (salvage_path && salvage_path[0]) {
        snprintf(child.salvage_path, sizeof(child.salvage_path), "%s", salvage_path);
    }
    if (timeout_ms > 0) {
        int64_t grace_ms = (timeout_ms >= 20000) ? 10000 : (timeout_ms / 4);
        child.deadline_budget_ms = timeout_ms;
        child.deadline_ms = pi_now_ms() + timeout_ms - grace_ms;
    }
    if (use_model == &custom_m) {
        child.custom_model = custom_m;
        child.model = &child.custom_model;
    }
    if (same_provider && parent->base_url) {
        free(child.base_url);
        child.base_url = pi_strdup(parent->base_url);
    }
    child.depth = parent->depth + 1;
    child.max_turns = max_turns;
    child.no_mcp = parent->no_mcp;
    child.no_skills = true;
    child.no_context_files = true;
    child.verbose = parent->verbose;
    if (tools_opt && pi_strcasecmp(tools_opt, "all") == 0) {
        /* Keep full toolset explicitly requested by caller. */
    } else if (tools_opt && pi_strcasecmp(tools_opt, "readonly") == 0) {
        (void)pi_agent_configure_tools(&child, "read,grep,find,ls", NULL, false, false);
    } else if (tools_opt && tools_opt[0]) {
        (void)pi_agent_configure_tools(&child, tools_opt, NULL, false, false);
    } else {
        (void)pi_agent_configure_tools(&child, "read,edit,write,bash,grep,find,ls", NULL, false, false);
    }
    pi_agent_refresh_system(&child);

    /* Inherit safety & control plane from parent agent. */
    child.require_approve = parent->require_approve;
    child.ext.ctx.confirm = parent->ext.ctx.confirm;
    child.ext.ctx.host_ctx = parent->ext.ctx.host_ctx;
    child.drain_steer = parent->drain_steer;
    child.steer_userdata = parent->steer_userdata;
    child.abort_ptr = parent->abort_ptr ? parent->abort_ptr : &parent->abort_flag;
    child.ext.ctx.abort_flag = child.abort_ptr;
    child.root_ag = parent->root_ag ? parent->root_ag : parent;

    StrBuf out, err;
    sb_init(&out);
    sb_init(&err);
    int64_t t0 = pi_now_ms();
    bool ok = pi_agent_prompt(&child, task, NULL, &out, &err);

    /* Retry up to 2x with backoff on transient first-turn errors (429/5xx/timeout/connection). */
    const int backoff_ms[2] = { 400, 1200 };
    for (int rtry = 0; rtry < 2; rtry++) {
        if (ok || parent_aborted(parent) || child.session.msg_count > 1 || !is_transient_subagent_err(err.data)) {
            break;
        }
        (void)poll(NULL, 0, backoff_ms[rtry]);
        sb_reset(&out);
        sb_reset(&err);
        ok = pi_agent_prompt(&child, task, NULL, &out, &err);
    }

    /* Anti-loss partial synthesis when worker hits max_turns or soft deadline before writing its final report. */
    bool is_partial = false;
    if (!ok && (child.hit_max_turns || child.hit_timeout) && !parent_aborted(parent)) {
        bool was_timeout = child.hit_timeout;
        child.no_tools = true;
        child.max_turns = 1;
        child.hit_max_turns = false;
        child.hit_timeout = false;
        child.deadline_ms = 0;
        StrBuf syn_out, syn_err;
        sb_init(&syn_out);
        sb_init(&syn_err);
        (void)pi_agent_prompt(
            &child,
            was_timeout
                ? "Time budget reached. Do NOT call any tools. Summarize everything you found or edited so far concisely, and note any remaining gaps."
                : "Turn budget reached. Do NOT call any tools. Summarize everything you found so far concisely, and note any remaining gaps.",
            NULL,
            &syn_out,
            &syn_err
        );
        sb_free(&syn_err);
        if (str_has_nonspace(syn_out.data)) {
            sb_reset(&out);
            if (was_timeout) {
                sb_printf(&out, "[partial: time budget reached] %s", syn_out.data);
            } else {
                sb_printf(&out, "[partial: reached max_turns (%d)] %s", max_turns, syn_out.data);
            }
            sb_reset(&err);
            ok = true;
            is_partial = true;
        }
        sb_free(&syn_out);
    }

    /* Anti-empty synthesis: if the worker finished cleanly without text, force 1 tool-less summary turn. */
    if (ok && !parent_aborted(parent) && !str_has_nonspace(out.data)) {
        child.no_tools = true;
        child.max_turns = 1;
        StrBuf syn_err;
        sb_init(&syn_err);
        sb_reset(&out);
        (void)pi_agent_prompt(&child, "Summarize your findings and final answer concisely now without calling any tools.", NULL, &out, &syn_err);
        sb_free(&syn_err);
        if (!str_has_nonspace(out.data)) {
            sb_puts(&out, "(subagent completed without final text output)");
        }
    }

    /* P1-01: Optional internal verify_cmd auto-compile-retry loop (0 coordinator turns). */
    if (ok && verify_cmd && verify_cmd[0] && !parent_aborted(parent)) {
        int max_vr = verify_retries;
        if (max_vr < 0) max_vr = 0;
        if (max_vr > 3) max_vr = 3;
        for (int vr = 0; vr <= max_vr; vr++) {
            StrBuf vout; sb_init(&vout);
            bool vpass = pi_subagent_run_verify_cmd(eff_cwd, verify_cmd, &vout);
            if (vpass) {
                if (vr > 0) sb_printf(&out, "\n[verify PASS: %s (fixed in %d internal retries)]", verify_cmd, vr);
                else sb_printf(&out, "\n[verify PASS: %s]", verify_cmd);
                sb_free(&vout);
                break;
            }
            size_t vlen = vout.len;
            const char *vclip = vout.data ? vout.data : "";
            if (vlen > 2000) {
                vclip += (vlen - 2000);
                vlen = 2000;
            }
            if (vr == max_vr || parent_aborted(parent)) {
                sb_printf(&out, "\n[verify FAIL after %d retries: %s]\n", max_vr, verify_cmd);
                if (vlen > 0) sb_putn(&out, vclip, vlen);
                ok = false;
                sb_reset(&err);
                sb_printf(&err, "verify_cmd failed after %d retries: %s", max_vr, verify_cmd);
                sb_free(&vout);
                break;
            }
            /* Feed failure directly back to the worker for a targeted fix. */
            child.no_tools = false;
            child.max_turns = 4;
            child.hit_max_turns = false;
            child.hit_timeout = false;
            child.deadline_ms = 0;
            StrBuf fix_prompt; sb_init(&fix_prompt);
            sb_printf(&fix_prompt, "Verification command `%s` failed:\n", verify_cmd);
            if (vlen > 0) sb_putn(&fix_prompt, vclip, vlen);
            sb_puts(&fix_prompt, "\nFix the errors minimally now, then summarize briefly.");
            sb_free(&vout);
            StrBuf fix_out, fix_err;
            sb_init(&fix_out);
            sb_init(&fix_err);
            bool fok = pi_agent_prompt(&child, fix_prompt.data, NULL, &fix_out, &fix_err);
            sb_free(&fix_prompt);
            if (fok && str_has_nonspace(fix_out.data)) {
                sb_reset(&out);
                sb_puts(&out, fix_out.data);
            }
            sb_free(&fix_out);
            sb_free(&fix_err);
        }
    }

    int64_t elapsed = pi_now_ms() - t0;
    PiSubagentStats st;
    memset(&st, 0, sizeof(st));
    st.ttft_ms = child.last_turn_ttft_ms;
    st.tok_per_sec = child.last_turn_tok_per_sec;
    st.input_tokens = child.session.total_usage.input_tokens;
    st.output_tokens = child.session.total_usage.output_tokens;
    st.cache_read_tokens = child.session.total_usage.cache_read_tokens;
    st.cost_usd = child.session.total_usage.cost_usd;
    st.partial = is_partial;
    if (stats_out) *stats_out = st;
    if (parent) {
        PiAgent *root = parent->root_ag ? parent->root_ag : parent;
        if (root->metrics.enabled) {
            root->metrics.worker_calls++;
            if (is_partial) root->metrics.worker_partial++;
            else if (ok) root->metrics.worker_ok++;
            else root->metrics.worker_err++;
        }
    }
    char *salvage_txt = (!ok) ? pi_agent_format_salvage(&child, child.hit_timeout ? "timed_out" : "error", elapsed) : NULL;
    pi_agent_free(&child);

    pi_subagent_log_add_ex(&parent->subagent_log, role, task, ok, elapsed, &st);

    StrBuf res;
    sb_init(&res);
    if (!ok) {
        if (is_error) *is_error = true;
        sb_printf(&res, "[subagent:%s error] %s", role && role[0] ? role : "worker", err.data ? err.data : "failed");
        if (salvage_txt && salvage_txt[0]) {
            sb_printf(&res, "\n[salvage] %s", salvage_txt);
        }
    } else {
        sb_printf(&res, "[subagent:%s]\n%s", role && role[0] ? role : "worker", out.data ? out.data : "");
    }
    free(salvage_txt);
    sb_free(&out);
    sb_free(&err);
    return sb_take(&res);
}

static char *run_single_subagent(
    PiAgent *parent,
    const char *task,
    const char *role,
    const char *provider_opt,
    const char *model_opt,
    const char *thinking_opt,
    const char *tools_opt,
    int max_turns,
    PiSubagentStats *stats_out,
    bool *is_error
) {
    return run_single_subagent_ex(parent, task, role, provider_opt, model_opt, thinking_opt,
        tools_opt, max_turns, 0, NULL, NULL, 0, stats_out, is_error);
}

typedef struct SubProc {
    size_t idx;
    pid_t pid;
    int fd;
    StrBuf cap;
    int64_t t0;
    int64_t deadline;
    char salvage_path[256];
    bool aborted;
    bool timed_out;
    bool truncated;
} SubProc;

static void kill_and_reap_subproc(pid_t pid) {
    if (kill(-pid, SIGKILL) != 0 && errno == ESRCH) {
        (void)kill(pid, SIGKILL);
    }
    int wst = 0;
    int64_t end_ms = pi_now_ms() + 1000;
    while (pi_now_ms() < end_ms) {
        if (waitpid(pid, &wst, WNOHANG) != 0) return;
        struct pollfd p = { .fd = -1, .events = 0, .revents = 0 };
        (void)poll(&p, 0, 20);
    }
    (void)kill(pid, SIGKILL);
    (void)waitpid(pid, &wst, 0);
}

static void close_inherited_parent_fds(PiAgent *parent) {
    if (!parent) return;
    if (parent->acp.stdin_fd >= 0) { close(parent->acp.stdin_fd); parent->acp.stdin_fd = -1; }
    if (parent->acp.stdout_fd >= 0) { close(parent->acp.stdout_fd); parent->acp.stdout_fd = -1; }
    if (parent->acp.stderr_fd >= 0) { close(parent->acp.stderr_fd); parent->acp.stderr_fd = -1; }
    parent->acp.pid = -1;
    parent->acp.connected = false;
    parent->acp.session_ready = false;
    for (size_t i = 0; i < parent->mcp.server_count; i++) {
        if (parent->mcp.servers[i].stdin_fd >= 0) {
            close(parent->mcp.servers[i].stdin_fd);
            parent->mcp.servers[i].stdin_fd = -1;
        }
        if (parent->mcp.servers[i].stdout_fd >= 0) {
            close(parent->mcp.servers[i].stdout_fd);
            parent->mcp.servers[i].stdout_fd = -1;
        }
        parent->mcp.servers[i].pid = -1;
        parent->mcp.servers[i].connected = false;
    }
}

/* Wire frame sent from a forked squad-lead child back to the parent. */
#define PI_REDUCE_WIRE_CAP (256 * 1024)

/* Run K squad-lead reducer subagents in parallel (up to max_conc) using the same
 * fork/poll machinery as the leaf pool. Falls back to in-process sequential
 * execution when approval gating is active. Fills squad_results[0..k-1] with
 * heap strings and returns the number of successful squads. */
static size_t run_squad_leads(
    PiAgent *parent,
    size_t k,
    size_t max_conc,
    char **squad_tasks,
    const char *reduce_provider,
    const char *reduce_model,
    const char *thinking_opt,
    const char *reduce_tools,
    int reduce_max_turns,
    char **squad_results,
    bool *squad_oks
) {
    size_t ok_squads = 0;
    const char *eff_tools = (reduce_tools && reduce_tools[0]) ? reduce_tools : "none";
    int eff_turns = reduce_max_turns >= 2 ? reduce_max_turns : 5;
    if (eff_turns > 16) eff_turns = 16;
    for (size_t i = 0; i < k; i++) {
        squad_results[i] = NULL;
        squad_oks[i] = false;
    }
    if (k == 0) return 0;

    if (parent->require_approve) {
        for (size_t i = 0; i < k; i++) {
            if (parent_aborted(parent)) {
                squad_results[i] = pi_strdup("[aborted]");
                continue;
            }
            bool serr = false;
            PiSubagentStats cst;
            memset(&cst, 0, sizeof(cst));
            squad_results[i] = run_single_subagent(
                parent, squad_tasks[i], "squad_lead", reduce_provider, reduce_model,
                thinking_opt, eff_tools, eff_turns, &cst, &serr);
            parent->session.total_usage.cost_usd += cst.cost_usd;
            if (parent->max_cost_usd > 0.0 && parent->session.total_usage.cost_usd >= parent->max_cost_usd) {
                parent->hit_max_cost = true;
                parent->abort_flag = 1;
            }
            squad_oks[i] = !serr;
            if (squad_oks[i]) ok_squads++;
        }
        return ok_squads;
    }

    SubProc *procs = (SubProc *)calloc(max_conc > 0 ? max_conc : 1, sizeof(SubProc));
    struct pollfd *pfds = (struct pollfd *)calloc(max_conc > 0 ? max_conc : 1, sizeof(struct pollfd));
    if (!procs || !pfds) {
        free(procs);
        free(pfds);
        for (size_t i = 0; i < k; i++) {
            squad_results[i] = pi_strdup("subagent squad-lead allocation failed");
        }
        return 0;
    }

    size_t active = 0;
    size_t next = 0;
    size_t cur_limit = max_conc > 0 ? max_conc : 1;
    char buf[4096];

    while (next < k || active > 0) {
        while (next < k && active < cur_limit) {
            if (parent_aborted(parent)) {
                size_t i = next++;
                squad_results[i] = pi_strdup("[aborted]");
                continue;
            }
            size_t i = next++;
            int fds[2];
            if (pipe(fds) != 0) {
                squad_results[i] = pi_strdup("pipe() failed");
                continue;
            }
            fcntl(fds[0], F_SETFD, FD_CLOEXEC);
            fcntl(fds[1], F_SETFD, FD_CLOEXEC);
            pid_t pid = fork();
            if (pid < 0) {
                close(fds[0]); close(fds[1]);
                squad_results[i] = pi_strdup("fork() failed");
                continue;
            }
            if (pid == 0) {
                if (setsid() < 0) (void)setpgid(0, 0);
                close(fds[0]);
                int devnull = open("/dev/null", O_RDWR);
                if (devnull >= 0) {
                    dup2(devnull, STDIN_FILENO);
                    dup2(devnull, STDOUT_FILENO);
                    dup2(devnull, STDERR_FILENO);
                    if (devnull > STDERR_FILENO) close(devnull);
                }
                pi_set_poll_tick(NULL, NULL);
                close_inherited_parent_fds(parent);

                bool serr = false;
                PiSubagentStats cst;
                memset(&cst, 0, sizeof(cst));
                char *sr = run_single_subagent(
                    parent, squad_tasks[i], "squad_lead", reduce_provider, reduce_model,
                    thinking_opt, eff_tools, eff_turns, &cst, &serr);
                unsigned char status_byte = serr ? 1 : 0;
                ssize_t w0 = write(fds[1], &status_byte, 1);
                (void)w0;
                ssize_t w1 = write(fds[1], &cst, sizeof(cst));
                (void)w1;
                size_t slen = sr ? strlen(sr) : 0;
                if (slen > PI_REDUCE_WIRE_CAP) slen = PI_REDUCE_WIRE_CAP;
                size_t off = 0;
                while (off < slen) {
                    ssize_t w = write(fds[1], sr + off, slen - off);
                    if (w <= 0) break;
                    off += (size_t)w;
                }
                free(sr);
                close(fds[1]);
                _exit(0);
            }
            close(fds[1]);
            fcntl(fds[0], F_SETFL, O_NONBLOCK);
            memset(&procs[active], 0, sizeof(procs[active]));
            procs[active].idx = i;
            procs[active].pid = pid;
            procs[active].fd = fds[0];
            procs[active].t0 = pi_now_ms();
            procs[active].deadline = procs[active].t0 + PI_SUBAGENT_DEFAULT_TIMEOUT_MS;
            sb_init(&procs[active].cap);
            active++;
        }
        if (active == 0) continue;

        for (size_t i = 0; i < active; i++) {
            pfds[i].fd = procs[i].fd;
            pfds[i].events = POLLIN;
            pfds[i].revents = 0;
        }
        int pr = poll(pfds, (nfds_t)active, 50);
        pi_fire_poll_tick();
        if (pr < 0 && errno == EINTR) continue;
        int64_t now = pi_now_ms();
        bool abort_now = parent_aborted(parent);

        size_t i = 0;
        while (i < active) {
            bool done = false;
            if (abort_now) {
                procs[i].aborted = true;
                done = true;
            } else if (now >= procs[i].deadline) {
                procs[i].timed_out = true;
                done = true;
            } else if (pr > 0 && (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                ssize_t r;
                size_t hdr_sz = 1 + sizeof(PiSubagentStats);
                while ((r = read(procs[i].fd, buf, sizeof(buf))) > 0) {
                    if (procs[i].cap.len < PI_REDUCE_WIRE_CAP + hdr_sz) {
                        size_t room = (PI_REDUCE_WIRE_CAP + hdr_sz) - procs[i].cap.len;
                        size_t take = (size_t)r < room ? (size_t)r : room;
                        sb_putn(&procs[i].cap, buf, take);
                        if ((size_t)r > take) procs[i].truncated = true;
                    } else {
                        procs[i].truncated = true;
                    }
                }
                if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) done = true;
            }
            if (done) {
                close(procs[i].fd);
                if (procs[i].aborted || procs[i].timed_out) {
                    kill_and_reap_subproc(procs[i].pid);
                } else {
                    int wst = 0;
                    waitpid(procs[i].pid, &wst, 0);
                }
                size_t idx = procs[i].idx;
                if (procs[i].aborted) {
                    squad_results[idx] = pi_strdup("[aborted]");
                    squad_oks[idx] = false;
                } else if (procs[i].timed_out) {
                    squad_results[idx] = pi_strdup("[timed out]");
                    squad_oks[idx] = false;
                } else if (procs[i].cap.len >= 1 + sizeof(PiSubagentStats)) {
                    size_t hdr_sz = 1 + sizeof(PiSubagentStats);
                    PiSubagentStats cst;
                    memcpy(&cst, procs[i].cap.data + 1, sizeof(cst));
                    parent->session.total_usage.cost_usd += cst.cost_usd;
                    if (parent->max_cost_usd > 0.0 && parent->session.total_usage.cost_usd >= parent->max_cost_usd) {
                        parent->hit_max_cost = true;
                        parent->abort_flag = 1;
                    }
                    squad_oks[idx] = (procs[i].cap.data[0] == 0);
                    StrBuf out;
                    sb_init(&out);
                    sb_putn(&out, procs[i].cap.data + hdr_sz, procs[i].cap.len - hdr_sz);
                    if (procs[i].truncated) sb_puts(&out, "\n[output truncated]");
                    squad_results[idx] = sb_take(&out);
                } else {
                    squad_results[idx] = pi_strdup("squad lead produced no output");
                    squad_oks[idx] = false;
                }
                if (squad_oks[idx]) ok_squads++;
                sb_free(&procs[i].cap);
                active--;
                if (i < active) procs[i] = procs[active];
            } else {
                i++;
            }
        }
    }

    free(procs);
    free(pfds);
    return ok_squads;
}

char *pi_subagent_exec(PiAgent *parent, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    if (!parent) {
        if (is_error) *is_error = true;
        return pi_strdup("subagent parent unavailable");
    }
    if (parent->depth >= PI_MAX_SUBAGENT_DEPTH) {
        if (is_error) *is_error = true;
        return pi_strdup("subagent max nesting depth (3) reached");
    }

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) {
        if (is_error) *is_error = true;
        return pi_strdup(jerr);
    }

    int default_timeout = (int)json_get_num(args, "timeout_ms", PI_SUBAGENT_DEFAULT_TIMEOUT_MS);
    if (default_timeout < 1000) default_timeout = 1000;
    if (default_timeout > 600000) default_timeout = 600000;

    JsonVal *tasks = json_obj_get(args, "tasks");
    const char *topo = json_get_str(args, "topology", "");
    if (strcmp(topo, "architect_workers") == 0) {
        const char *goal = json_get_str(args, "goal", NULL);
        if (!goal || !goal[0]) goal = json_get_str(args, "task", NULL);
        if (!goal || !goal[0]) {
            json_free(args);
            if (is_error) *is_error = true;
            return pi_strdup("architect_workers requires 'goal' (or 'task')");
        }
        char *goal_copy = pi_strdup(goal);
        char *arch_prov = json_get_str(args, "architect_provider", NULL) ? pi_strdup(json_get_str(args, "architect_provider", NULL)) : NULL;
        char *arch_mod = json_get_str(args, "architect_model", NULL) ? pi_strdup(json_get_str(args, "architect_model", NULL)) : NULL;
        char *wrk_prov = json_get_str(args, "worker_provider", NULL) ? pi_strdup(json_get_str(args, "worker_provider", NULL)) : NULL;
        char *wrk_mod = json_get_str(args, "worker_model", NULL) ? pi_strdup(json_get_str(args, "worker_model", NULL)) : NULL;
        char *verify_cmd = json_get_str(args, "verify_cmd", NULL) ? pi_strdup(json_get_str(args, "verify_cmd", NULL)) : NULL;
        int max_fix = (int)json_get_num(args, "max_fix_rounds", 1);
        if (max_fix < 0) max_fix = 0;
        if (max_fix > 2) max_fix = 2;
        int wrk_turns = (int)json_get_num(args, "worker_max_turns", 10);
        if (wrk_turns < 2) wrk_turns = 2;
        if (wrk_turns > 30) wrk_turns = 30;
        json_free(args);

        if (!wrk_prov && !wrk_mod && pi_auth_status("fireworks-ai", NULL) != PI_AUTH_NONE) {
            wrk_prov = pi_strdup("fireworks-ai");
            wrk_mod = pi_strdup("fw-deepseek-ultrafast");
        }

        /* Stage 1: Architect plans disjoint write_paths + worker contracts */
        StrBuf arch_task; sb_init(&arch_task);
        sb_printf(&arch_task,
            "You are the Architect. Inspect the codebase and break this goal into independent parallel edit tasks.\n"
            "Return ONLY valid JSON (no prose) matching:\n"
            "{\"plan\":\"short summary\",\"workers\":[{\"role\":\"label\",\"write_paths\":[\"rel/path.c\"],\"task\":\"exact edit instructions\"}]}\n"
            "Every worker's write_paths MUST be strictly disjoint.\n\nGoal:\n%s",
            goal_copy);
        bool arch_err = false;
        PiSubagentStats arch_st; memset(&arch_st, 0, sizeof(arch_st));
        char *arch_out = run_single_subagent(parent, arch_task.data, "architect", arch_prov, arch_mod, NULL, "readonly", 8, &arch_st, &arch_err);
        sb_free(&arch_task);
        parent->session.total_usage.cost_usd += arch_st.cost_usd;

        /* Extract JSON object from architect output (strip optional ```json fences) */
        JsonVal *plan_json = NULL;
        if (!arch_err && arch_out && arch_out[0]) {
            const char *jb = strchr(arch_out, '{');
            const char *je = strrchr(arch_out, '}');
            if (jb && je && je > jb) {
                char *jstr = pi_strndup(jb, (size_t)(je - jb + 1));
                char jerr[128];
                plan_json = json_parse(jstr, jerr, sizeof(jerr));
                free(jstr);
            }
        }
        JsonVal *workers = plan_json ? json_obj_get(plan_json, "workers") : NULL;
        size_t wn = (workers && workers->type == JSON_ARR) ? json_arr_len(workers) : 0;
        if (!plan_json || wn == 0) {
            StrBuf out; sb_init(&out);
            sb_printf(&out, "[architect_workers: architect failed to produce valid workers JSON]\n%s", arch_out ? arch_out : "(empty)");
            json_free(plan_json); free(arch_out);
            free(goal_copy); free(arch_prov); free(arch_mod); free(wrk_prov); free(wrk_mod); free(verify_cmd);
            if (is_error) *is_error = true;
            return sb_take(&out);
        }

        /* Stage 2: Execute parallel workers via disjoint write_paths batch */
        StrBuf batch; sb_init(&batch);
        sb_puts(&batch, "{\"tasks\":[");
        for (size_t i = 0; i < wn; i++) {
            if (i > 0) sb_putc(&batch, ',');
            JsonVal *w = json_arr_get(workers, i);
            sb_puts(&batch, "{\"role\":");
            json_write_escaped(&batch, json_get_str(w, "role", "worker"));
            sb_puts(&batch, ",\"task\":");
            json_write_escaped(&batch, json_get_str(w, "task", ""));
            if (wrk_prov) { sb_puts(&batch, ",\"provider\":"); json_write_escaped(&batch, wrk_prov); }
            if (wrk_mod) { sb_puts(&batch, ",\"model\":"); json_write_escaped(&batch, wrk_mod); }
            sb_printf(&batch, ",\"max_turns\":%d", wrk_turns);
            JsonVal *wps = json_obj_get(w, "write_paths");
            if (wps && wps->type == JSON_ARR && json_arr_len(wps) > 0) {
                sb_puts(&batch, ",\"write_paths\":[");
                for (size_t k = 0; k < json_arr_len(wps); k++) {
                    if (k > 0) sb_putc(&batch, ',');
                    JsonVal *wp = json_arr_get(wps, k);
                    json_write_escaped(&batch, (wp && wp->type == JSON_STR && wp->str_val) ? wp->str_val : "");
                }
                sb_putc(&batch, ']');
            }
            sb_putc(&batch, '}');
        }
        sb_puts(&batch, "]}");
        const char *plan_text = json_get_str(plan_json, "plan", "");
        char *plan_copy = pi_strdup(plan_text ? plan_text : "");
        json_free(plan_json);
        free(arch_out);

        bool w_err = false;
        char *w_out = pi_subagent_exec(parent, batch.data, &w_err);
        sb_free(&batch);

        /* Stage 3: Verify + targeted fix loop */
        bool verify_ok = true;
        int fix_rounds = 0;
        char *last_verify = NULL;
        if (verify_cmd && verify_cmd[0]) {
            for (;;) {
                StrBuf vaj; sb_init(&vaj);
                sb_puts(&vaj, "{\"command\":");
                json_write_escaped(&vaj, verify_cmd);
                sb_puts(&vaj, ",\"timeout_ms\":180000}");
                bool verr = false;
                free(last_verify);
                last_verify = pi_tool_bash_ex(parent->cwd, vaj.data, parent->offload_mode, parent->abort_ptr ? parent->abort_ptr : &parent->abort_flag, &verr);
                sb_free(&vaj);
                verify_ok = !verr;
                if (verify_ok || fix_rounds >= max_fix || parent_aborted(parent)) break;
                fix_rounds++;
                StrBuf ftask; sb_init(&ftask);
                sb_printf(&ftask,
                    "Fix the verification failure below for goal: %s\n\nCommand: %s\nOutput:\n%.4000s",
                    goal_copy, verify_cmd, last_verify ? last_verify : "");
                bool ferr = false;
                PiSubagentStats fst; memset(&fst, 0, sizeof(fst));
                char *fout = run_single_subagent(parent, ftask.data, "fixer", wrk_prov, wrk_mod, NULL, "all", wrk_turns, &fst, &ferr);
                sb_free(&ftask);
                free(fout);
                parent->session.total_usage.cost_usd += fst.cost_usd;
            }
        }

        StrBuf res; sb_init(&res);
        sb_printf(&res, "[architect_workers: %zu workers, verify=%s, fix_rounds=%d]\nPlan: %s\n\n%s",
            wn, verify_cmd ? (verify_ok ? "PASS" : "FAIL") : "skipped", fix_rounds,
            plan_copy, w_out ? w_out : "");
        if (last_verify && verify_cmd) {
            sb_printf(&res, "\n\n--- verify (%s) ---\n%.2000s", verify_ok ? "PASS" : "FAIL", last_verify);
        }
        if ((w_err || !verify_ok) && is_error) *is_error = true;
        free(plan_copy); free(w_out); free(last_verify);
        free(goal_copy); free(arch_prov); free(arch_mod); free(wrk_prov); free(wrk_mod); free(verify_cmd);
        return sb_take(&res);
    }
    if (tasks && tasks->type == JSON_ARR && json_arr_len(tasks) > 0) {
        size_t n = json_arr_len(tasks);
        if (n > PI_MAX_PARALLEL_SUBAGENTS) n = PI_MAX_PARALLEL_SUBAGENTS;
        size_t max_conc = resolve_subagent_concurrency(args);
        int req_cap = (int)json_get_num(args, "max_output_chars", 0);
        /* 2-layer map-reduce options (all optional; ignored unless effective). */
        size_t eff_squad_size = resolve_eff_squad_size(args);
        bool map_reduce = (eff_squad_size > 0 && n > eff_squad_size &&
                           parent->depth + 2 <= PI_MAX_SUBAGENT_DEPTH);
        char *reduce_prompt = NULL;
        char *reduce_model = NULL;
        char *reduce_provider = NULL;
        char *reduce_tools = NULL;
        int reduce_max_turns = 5;
        if (map_reduce) {
            const char *rp = json_get_str(args, "reduce_prompt", NULL);
            const char *rm = json_get_str(args, "reduce_model", NULL);
            const char *rpv = json_get_str(args, "reduce_provider", NULL);
            const char *rtl = json_get_str(args, "reduce_tools", NULL);
            if (rp && rp[0]) reduce_prompt = pi_strdup(rp);
            if (rm && rm[0]) reduce_model = pi_strdup(rm);
            if (rpv && rpv[0]) reduce_provider = pi_strdup(rpv);
            if (rtl && rtl[0]) reduce_tools = pi_strdup(rtl);
            int rmt = (int)json_get_num(args, "reduce_max_turns", 5);
            if (rmt < 2) rmt = 2;
            if (rmt > 16) rmt = 16;
            reduce_max_turns = rmt;
        }
        /* Auto-scale the inline cap for large batches: split a 64 KB inline budget
         * across workers, clamped to 512..4096 (64 workers -> 1024 chars each).
         * For very large batches (n > 128) the floor drops to 256 so 512 workers
         * stay bounded under ~128 KB total inline. The full worker output is
         * spilled to a private /tmp/pi_sub_XXXXXX dir. */
        size_t per_cap = 0;
        if (req_cap > 0) {
            per_cap = (size_t)req_cap;
            if (per_cap < 256) per_cap = 256;
            if (per_cap > PI_SUBAGENT_CAP_MAX) per_cap = PI_SUBAGENT_CAP_MAX;
        } else if (n > 8) {
            size_t per_min = (n > PI_SUBAGENT_BATCH_LARGE_N)
                ? PI_SUBAGENT_BATCH_PER_MIN_LARGE
                : PI_SUBAGENT_BATCH_PER_MIN;
            per_cap = PI_SUBAGENT_BATCH_TOTAL_CAP / n;
            if (per_cap < per_min) per_cap = per_min;
            if (per_cap > PI_SUBAGENT_BATCH_PER_MAX) per_cap = PI_SUBAGENT_BATCH_PER_MAX;
        } else {
            per_cap = PI_SUBAGENT_CAP_MAX;
        }
        /* Wire budget: how much the child sends / the parent buffers before spilling. */
        size_t wire_cap = (req_cap > 0)
            ? per_cap
            : (n > 8 ? PI_SUBAGENT_BATCH_TOTAL_CAP : PI_SUBAGENT_CAP_MAX);

        char **task_strs = (char **)calloc(n, sizeof(char *));
        char **roles = (char **)calloc(n, sizeof(char *));
        char **providers = (char **)calloc(n, sizeof(char *));
        char **models = (char **)calloc(n, sizeof(char *));
        char **thinkings = (char **)calloc(n, sizeof(char *));
        char **tools_arr = (char **)calloc(n, sizeof(char *));
        char ***write_paths = (char ***)calloc(n, sizeof(char **));
        size_t *write_path_counts = (size_t *)calloc(n, sizeof(size_t));
        int *turns = (int *)calloc(n, sizeof(int));
        int *timeouts = (int *)calloc(n, sizeof(int));
        char **results = (char **)calloc(n, sizeof(char *));
        bool *oks = (bool *)calloc(n, sizeof(bool));
        int64_t *elapsed_arr = (int64_t *)calloc(n, sizeof(int64_t));
        PiSubagentStats *stats_arr = (PiSubagentStats *)calloc(n, sizeof(PiSubagentStats));
        char **verify_cmds = (char **)calloc(n, sizeof(char *));
        int *verify_retries_arr = (int *)calloc(n, sizeof(int));
        const char *shared_vcmd = json_get_str(args, "verify_cmd", NULL);
        int shared_vret = (int)json_get_num(args, "verify_retries", 2);
        if (shared_vret < 0) shared_vret = 0;
        if (shared_vret > 3) shared_vret = 3;
        const char *batch_vcmd_raw = json_get_str(args, "batch_verify_cmd", NULL);
        char *batch_vcmd = (batch_vcmd_raw && batch_vcmd_raw[0]) ? pi_strdup(batch_vcmd_raw) : NULL;
        int batch_vretries = (int)json_get_num(args, "batch_verify_retries", 1);
        if (batch_vretries < 0) batch_vretries = 0;
        if (batch_vretries > 2) batch_vretries = 2;

        const char *eff_cwd = pi_agent_effective_cwd(parent);
        char *shared_preflight = build_preflight_from_json(parent, eff_cwd,
            json_obj_get(args, "preload_files"),
            json_obj_get(args, "context_symbols"));

        for (size_t i = 0; i < n; i++) {
            JsonVal *it = json_arr_get(tasks, i);
            const char *t = json_get_str(it, "task", "");
            const char *r = json_get_str(it, "role", "worker");
            const char *pv = json_get_str(it, "provider", NULL);
            const char *m = json_get_str(it, "model", NULL);
            const char *th = json_get_str(it, "thinking", NULL);
            const char *tl_opt = json_get_str(it, "tools", NULL);
            int tm = (int)json_get_num(it, "timeout_ms", default_timeout);
            if (tm < 1000) tm = 1000;
            if (tm > 600000) tm = 600000;
            char *task_pf = build_preflight_from_json(parent, eff_cwd,
                json_obj_get(it, "preload_files"),
                json_obj_get(it, "context_symbols"));
            if (shared_preflight || task_pf) {
                StrBuf tf; sb_init(&tf);
                if (shared_preflight) sb_puts(&tf, shared_preflight);
                if (task_pf) sb_puts(&tf, task_pf);
                sb_puts(&tf, t ? t : "");
                task_strs[i] = sb_take(&tf);
                free(task_pf);
            } else {
                task_strs[i] = pi_strdup(t);
            }
            roles[i] = pi_strdup(r && r[0] ? r : "worker");
            providers[i] = pv ? pi_strdup(pv) : NULL;
            models[i] = m ? pi_strdup(m) : NULL;
            thinkings[i] = th ? pi_strdup(th) : NULL;
            tools_arr[i] = tl_opt ? pi_strdup(tl_opt) : NULL;
            turns[i] = (int)json_get_num(it, "max_turns", 15);
            timeouts[i] = tm;
            const char *ivc = json_get_str(it, "verify_cmd", shared_vcmd);
            verify_cmds[i] = (ivc && ivc[0]) ? pi_strdup(ivc) : NULL;
            int ivr = (int)json_get_num(it, "verify_retries", shared_vret);
            if (ivr < 0) ivr = 0;
            if (ivr > 3) ivr = 3;
            verify_retries_arr[i] = ivr;

            /* Optional per-task write_paths: resolved absolute paths this worker may write. */
            JsonVal *wpv = json_obj_get(it, "write_paths");
            if (wpv && wpv->type == JSON_ARR && json_arr_len(wpv) > 0) {
                size_t wn = json_arr_len(wpv);
                char **wlist = (char **)calloc(wn, sizeof(char *));
                size_t wcount = 0;
                for (size_t k = 0; k < wn; k++) {
                    JsonVal *el = json_arr_get(wpv, k);
                    if (!el || el->type != JSON_STR) continue;
                    const char *raw = el->str_val;
                    if (!raw || !raw[0]) continue;
                    char *resolved = pi_path_resolve(eff_cwd, raw);
                    if (!resolved) continue;
                    strip_trailing_slashes(resolved);
                    wlist[wcount++] = resolved;
                }
                if (wcount > 0) {
                    write_paths[i] = wlist;
                    write_path_counts[i] = wcount;
                } else {
                    free(wlist);
                }
            }
        }
        json_free(args);
        free(shared_preflight);

        /* Reject overlapping write_paths across tasks before launching any worker. */
        for (size_t i = 0; i < n; i++) {
            if (!write_paths[i]) continue;
            for (size_t j = i + 1; j < n; j++) {
                if (!write_paths[j]) continue;
                const char *conflict = NULL;
                for (size_t a = 0; a < write_path_counts[i] && !conflict; a++) {
                    for (size_t b = 0; b < write_path_counts[j]; b++) {
                        if (paths_overlap(write_paths[i][a], write_paths[j][b])) {
                            conflict = write_paths[i][a];
                            break;
                        }
                    }
                }
                if (conflict) {
                    StrBuf msg;
                    sb_init(&msg);
                    sb_printf(&msg, "subagent write_paths conflict between task #%zu and task #%zu on '%s'",
                        i + 1, j + 1, conflict);
                    for (size_t k = 0; k < n; k++) {
                        free(task_strs[k]);
                        free(roles[k]);
                        free(providers[k]);
                        free(models[k]);
                        free(thinkings[k]);
                        free(tools_arr[k]);
                        free(verify_cmds[k]);
                        free_write_paths(write_paths[k], write_path_counts[k]);
                    }
                    free(verify_cmds); free(verify_retries_arr);
                    free(task_strs); free(roles); free(providers); free(models); free(thinkings);
                    free(tools_arr); free(write_paths); free(write_path_counts);
                    free(turns); free(timeouts); free(results); free(oks);
                    free(elapsed_arr); free(stats_arr);
                    free(reduce_prompt); free(reduce_model); free(reduce_provider); free(reduce_tools);
                    free(batch_vcmd);
                    if (is_error) *is_error = true;
                    return sb_take(&msg);
                }
            }
        }

        /* When approval gating is active, run tasks sequentially in-process so interactive RPC approvals work safely. */
        size_t done_count = 0, ok_count = 0, err_count = 0;
        char spill_dir[64] = {0};
        int64_t batch_t0 = pi_now_ms();
        if (parent->require_approve) {
            for (size_t i = 0; i < n; i++) {
                if (parent_aborted(parent)) {
                    oks[i] = false;
                    results[i] = pi_strdup("[aborted]");
                    done_count++; err_count++;
                    emit_subagent_progress(parent, done_count, n, 0, ok_count, err_count, roles[i], false, 0, NULL);
                    continue;
                }
                int64_t t0 = pi_now_ms();
                bool serr = false;
                /* Save/restore PI_WRITE_SCOPE around the in-process worker. */
                char *prev_scope = NULL;
                const char *old_scope = getenv("PI_WRITE_SCOPE");
                if (old_scope) prev_scope = pi_strdup(old_scope);
                char *scope_env = build_write_scope_env(write_paths[i], write_path_counts[i]);
                if (scope_env) setenv("PI_WRITE_SCOPE", scope_env, 1);
                else if (write_paths[i]) unsetenv("PI_WRITE_SCOPE");
                const char *tools_for_task = tools_arr[i];
                if (write_paths[i] && (!tools_for_task || !tools_for_task[0])) {
                    tools_for_task = PI_WRITE_SCOPE_DEFAULT_TOOLS;
                }
                char *task_for_child = task_strs[i];
                StrBuf scoped_task;
                sb_init(&scoped_task);
                if (write_paths[i]) {
                    sb_puts(&scoped_task, "[write_paths: ");
                    for (size_t k = 0; k < write_path_counts[i]; k++) {
                        if (k > 0) sb_puts(&scoped_task, ", ");
                        sb_puts(&scoped_task, write_paths[i][k]);
                    }
                    sb_puts(&scoped_task, "]\n");
                    sb_puts(&scoped_task, task_strs[i] ? task_strs[i] : "");
                    task_for_child = scoped_task.data ? scoped_task.data : task_strs[i];
                }
                results[i] = run_single_subagent_ex(parent, task_for_child, roles[i], providers[i], models[i], thinkings[i], tools_for_task, turns[i], timeouts[i], NULL, verify_cmds[i], verify_retries_arr[i], &stats_arr[i], &serr);
                sb_free(&scoped_task);
                if (scope_env || write_paths[i]) {
                    if (prev_scope) setenv("PI_WRITE_SCOPE", prev_scope, 1);
                    else unsetenv("PI_WRITE_SCOPE");
                }
                free(scope_env);
                free(prev_scope);
                elapsed_arr[i] = pi_now_ms() - t0;
                oks[i] = !serr;
                done_count++;
                if (oks[i]) ok_count++; else err_count++;
                emit_subagent_progress(parent, done_count, n, 0, ok_count, err_count, roles[i], oks[i], elapsed_arr[i], &stats_arr[i]);
            }
        } else {
            SubProc *procs = (SubProc *)calloc(max_conc, sizeof(SubProc));
            struct pollfd *pfds = (struct pollfd *)calloc(max_conc, sizeof(struct pollfd));
            if (!procs || !pfds) {
                free(procs);
                free(pfds);
                for (size_t i = 0; i < n; i++) {
                    results[i] = pi_strdup("subagent pool allocation failed");
                }
            } else {
                size_t active = 0;
                size_t next_to_launch = 0;
                size_t cur_limit = max_conc;
                size_t ok_streak = 0;
                int64_t cooldown_until_ms = 0;
                char buf[4096];

                while (next_to_launch < n || active > 0) {
                    while (next_to_launch < n && active < cur_limit) {
                        if (parent_aborted(parent)) {
                            size_t i = next_to_launch++;
                            oks[i] = false;
                            results[i] = pi_strdup("[aborted]");
                            done_count++; err_count++;
                            emit_subagent_progress(parent, done_count, n, active, ok_count, err_count, roles[i], false, 0, NULL);
                            continue;
                        }
                        if (pi_now_ms() < cooldown_until_ms) {
                            if (active == 0) (void)poll(NULL, 0, 50);
                            break;
                        }
                        size_t i = next_to_launch++;
                        if (active > 0) (void)poll(NULL, 0, 15); /* light burst stagger */
                        int fds[2];
                        if (pipe(fds) != 0) {
                            results[i] = pi_strdup("pipe() failed");
                            done_count++; err_count++;
                            emit_subagent_progress(parent, done_count, n, active, ok_count, err_count, roles[i], false, 0, NULL);
                            continue;
                        }
                        fcntl(fds[0], F_SETFD, FD_CLOEXEC);
                        fcntl(fds[1], F_SETFD, FD_CLOEXEC);
                        char salv_path[256];
                        snprintf(salv_path, sizeof(salv_path), "/tmp/pi_sub_salvage_%ld_%zu.txt", (long)getpid(), i);
                        unlink(salv_path);
                        pid_t pid = fork();
                        if (pid < 0) {
                            close(fds[0]); close(fds[1]);
                            results[i] = pi_strdup("fork() failed");
                            done_count++; err_count++;
                            emit_subagent_progress(parent, done_count, n, active, ok_count, err_count, roles[i], false, 0, NULL);
                            continue;
                        }
                        if (pid == 0) {
                            if (setsid() < 0) (void)setpgid(0, 0);
                            close(fds[0]);
                            /* Detach stdio & parent daemon handles so child cannot corrupt RPC stdout or hold pipes open. */
                            int devnull = open("/dev/null", O_RDWR);
                            if (devnull >= 0) {
                                dup2(devnull, STDIN_FILENO);
                                dup2(devnull, STDOUT_FILENO);
                                dup2(devnull, STDERR_FILENO);
                                if (devnull > STDERR_FILENO) close(devnull);
                            }
                            pi_set_poll_tick(NULL, NULL);
                            close_inherited_parent_fds(parent);

                            /* Apply per-task write_paths scope + default tool profile (no bash). */
                            char *scope_env = build_write_scope_env(write_paths[i], write_path_counts[i]);
                            if (scope_env) setenv("PI_WRITE_SCOPE", scope_env, 1);
                            else unsetenv("PI_WRITE_SCOPE");
                            const char *tools_for_task = tools_arr[i];
                            if (write_paths[i] && (!tools_for_task || !tools_for_task[0])) {
                                tools_for_task = PI_WRITE_SCOPE_DEFAULT_TOOLS;
                            }
                            char *task_for_child = task_strs[i];
                            StrBuf scoped_task;
                            sb_init(&scoped_task);
                            if (write_paths[i]) {
                                sb_puts(&scoped_task, "[write_paths: ");
                                for (size_t k = 0; k < write_path_counts[i]; k++) {
                                    if (k > 0) sb_puts(&scoped_task, ", ");
                                    sb_puts(&scoped_task, write_paths[i][k]);
                                }
                                sb_puts(&scoped_task, "]\n");
                                sb_puts(&scoped_task, task_strs[i] ? task_strs[i] : "");
                                task_for_child = scoped_task.data ? scoped_task.data : task_strs[i];
                            }

                            bool serr = false;
                            PiSubagentStats cst;
                            memset(&cst, 0, sizeof(cst));
                            char *sr = run_single_subagent_ex(parent, task_for_child, roles[i], providers[i], models[i], thinkings[i], tools_for_task, turns[i], timeouts[i], salv_path, verify_cmds[i], verify_retries_arr[i], &cst, &serr);
                            sb_free(&scoped_task);
                            free(scope_env);
                            unsigned char status_byte = serr ? 1 : 0;
                            ssize_t w0 = write(fds[1], &status_byte, 1);
                            (void)w0;
                            ssize_t w1 = write(fds[1], &cst, sizeof(cst));
                            (void)w1;
                            size_t slen = sr ? strlen(sr) : 0;
                            if (slen > wire_cap) slen = wire_cap;
                            size_t off = 0;
                            while (off < slen) {
                                ssize_t w = write(fds[1], sr + off, slen - off);
                                if (w <= 0) break;
                                off += (size_t)w;
                            }
                            free(sr);
                            close(fds[1]);
                            _exit(0);
                        }
                        close(fds[1]);
                        fcntl(fds[0], F_SETFL, O_NONBLOCK);
                        memset(&procs[active], 0, sizeof(procs[active]));
                        procs[active].idx = i;
                        procs[active].pid = pid;
                        procs[active].fd = fds[0];
                        procs[active].t0 = pi_now_ms();
                        procs[active].deadline = procs[active].t0 + timeouts[i];
                        snprintf(procs[active].salvage_path, sizeof(procs[active].salvage_path), "%s", salv_path);
                        sb_init(&procs[active].cap);
                        active++;
                    }
                    if (active == 0) continue;

                    for (size_t i = 0; i < active; i++) {
                        pfds[i].fd = procs[i].fd;
                        pfds[i].events = POLLIN;
                        pfds[i].revents = 0;
                    }
                    int pr = poll(pfds, (nfds_t)active, 50);
                    pi_fire_poll_tick();
                    if (pr < 0 && errno == EINTR) continue;
                    int64_t now = pi_now_ms();
                    bool abort_now = parent_aborted(parent);

                    size_t i = 0;
                    while (i < active) {
                        bool done = false;
                        if (abort_now) {
                            procs[i].aborted = true;
                            done = true;
                        } else if (now >= procs[i].deadline) {
                            procs[i].timed_out = true;
                            done = true;
                        } else if (pr > 0 && (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                            ssize_t r;
                            size_t hdr_sz = 1 + sizeof(PiSubagentStats);
                            while ((r = read(procs[i].fd, buf, sizeof(buf))) > 0) {
                                if (procs[i].cap.len < wire_cap + hdr_sz) {
                                    size_t room = (wire_cap + hdr_sz) - procs[i].cap.len;
                                    size_t take = (size_t)r < room ? (size_t)r : room;
                                    sb_putn(&procs[i].cap, buf, take);
                                    if ((size_t)r > take) procs[i].truncated = true;
                                } else {
                                    procs[i].truncated = true;
                                }
                            }
                            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) done = true;
                        }
                        if (done) {
                            close(procs[i].fd);
                            if (procs[i].aborted || procs[i].timed_out) {
                                kill_and_reap_subproc(procs[i].pid);
                            } else {
                                int wst = 0;
                                waitpid(procs[i].pid, &wst, 0);
                            }
                            size_t idx = procs[i].idx;
                            elapsed_arr[idx] = pi_now_ms() - procs[i].t0;
                            if (procs[i].aborted) {
                                oks[idx] = false;
                                results[idx] = pi_strdup("[aborted]");
                            } else if (procs[i].timed_out) {
                                oks[idx] = false;
                                char *salv = procs[i].salvage_path[0] ? pi_read_file(procs[i].salvage_path, NULL) : NULL;
                                StrBuf tm_out; sb_init(&tm_out);
                                sb_printf(&tm_out, "[timed out after %.1fs]", (double)elapsed_arr[idx] / 1000.0);
                                if (salv && salv[0]) {
                                    sb_printf(&tm_out, "\n[salvage] %s", salv);
                                }
                                free(salv);
                                results[idx] = sb_take(&tm_out);
                            } else if (procs[i].cap.len >= 1 + sizeof(PiSubagentStats)) {
                                size_t hdr_sz = 1 + sizeof(PiSubagentStats);
                                oks[idx] = (procs[i].cap.data[0] == 0);
                                memcpy(&stats_arr[idx], procs[i].cap.data + 1, sizeof(PiSubagentStats));
                                parent->session.total_usage.cost_usd += stats_arr[idx].cost_usd;
                                if (parent->max_cost_usd > 0.0 && parent->session.total_usage.cost_usd >= parent->max_cost_usd) {
                                    parent->hit_max_cost = true;
                                    parent->abort_flag = 1;
                                }
                                StrBuf out;
                                sb_init(&out);
                                sb_putn(&out, procs[i].cap.data + hdr_sz, procs[i].cap.len - hdr_sz);
                                if (out.len > per_cap) {
                                    /* Spill the full worker output and truncate the inline copy. */
                                    char *spilled = spill_and_truncate(out.data ? out.data : "", per_cap, idx, roles[idx], spill_dir, sizeof(spill_dir));
                                    sb_free(&out);
                                    results[idx] = spilled;
                                } else {
                                    if (procs[i].truncated) sb_puts(&out, "\n[output truncated]");
                                    results[idx] = sb_take(&out);
                                }
                            } else {
                                oks[idx] = false;
                                results[idx] = pi_strdup("subagent produced no output");
                            }
                            /* Adaptive 429 auto-throttle */
                            if (!oks[idx] && results[idx] &&
                                (strstr(results[idx], "429") != NULL || pi_icontains(results[idx], "rate limit"))) {
                                cur_limit = cur_limit / 2;
                                if (cur_limit < 2) cur_limit = 2;
                                ok_streak = 0;
                                cooldown_until_ms = pi_now_ms() + 800;
                            } else if (oks[idx]) {
                                ok_streak++;
                                if (ok_streak >= 4 && cur_limit < max_conc) {
                                    cur_limit++;
                                    ok_streak = 0;
                                }
                            }
                            if (procs[i].salvage_path[0]) unlink(procs[i].salvage_path);
                            sb_free(&procs[i].cap);
                            active--;
                            if (i < active) procs[i] = procs[active];
                            done_count++;
                            if (oks[idx]) ok_count++; else err_count++;
                            emit_subagent_progress(parent, done_count, n, active, ok_count, err_count, roles[idx], oks[idx], elapsed_arr[idx], &stats_arr[idx]);
                        } else {
                            i++;
                        }
                    }
                }
                free(procs);
                free(pfds);
            }
        }

        int64_t wall_ms = pi_now_ms() - batch_t0;

        /* P0-03: Optional batch-level verify command with compiler-error ownership routing. */
        StrBuf batch_verify_summary;
        sb_init(&batch_verify_summary);
        bool batch_verify_failed = false;
        if (batch_vcmd && batch_vcmd[0] && !parent_aborted(parent)) {
            StrBuf bv_out;
            sb_init(&bv_out);
            bool bv_pass = false;
            int bv_rounds = 0;
            for (int bvr = 0; bvr <= batch_vretries; bvr++) {
                sb_reset(&bv_out);
                bv_pass = pi_subagent_run_verify_cmd(eff_cwd, batch_vcmd, &bv_out);
                bv_rounds = bvr;
                if (bv_pass) break;
                if (bvr >= batch_vretries || parent_aborted(parent)) break;

                char *err_files[32];
                size_t ef_count = pi_subagent_parse_error_files(bv_out.data ? bv_out.data : "", err_files, 32);
                size_t routed = 0;
                for (size_t i = 0; i < n && !parent_aborted(parent); i++) {
                    if (!write_paths[i] || write_path_counts[i] == 0) continue;
                    StrBuf matched_files;
                    sb_init(&matched_files);
                    size_t mcount = 0;
                    for (size_t e = 0; e < ef_count; e++) {
                        bool hit = false;
                        for (size_t wp = 0; wp < write_path_counts[i]; wp++) {
                            if (error_path_matches_scope(eff_cwd, err_files[e], write_paths[i][wp])) {
                                hit = true;
                                break;
                            }
                        }
                        if (hit) {
                            if (mcount > 0) sb_puts(&matched_files, ", ");
                            sb_puts(&matched_files, err_files[e]);
                            mcount++;
                        }
                    }
                    if (mcount == 0) {
                        sb_free(&matched_files);
                        continue;
                    }
                    routed++;
                    StrBuf fix_prompt;
                    sb_init(&fix_prompt);
                    sb_printf(&fix_prompt,
                        "Batch verification command `%s` failed on file(s) you own (%s).\n"
                        "Fix ONLY the compiler/test errors in your write_paths scope and stop.\n\n"
                        "Original task:\n%s\n\nCompiler/verify output:\n",
                        batch_vcmd, matched_files.data ? matched_files.data : "", task_strs[i] ? task_strs[i] : "");
                    if (bv_out.data && bv_out.len > 0) {
                        size_t take = bv_out.len > 6000 ? 6000 : bv_out.len;
                        size_t start = bv_out.len - take;
                        sb_putn(&fix_prompt, bv_out.data + start, take);
                    }
                    sb_free(&matched_files);

                    const char *old_scope = getenv("PI_WRITE_SCOPE");
                    char *prev_scope = old_scope ? pi_strdup(old_scope) : NULL;
                    char *scope_env = build_write_scope_env(write_paths[i], write_path_counts[i]);
                    if (scope_env) setenv("PI_WRITE_SCOPE", scope_env, 1);
                    free(scope_env);

                    const char *tools_for_fix = (tools_arr[i] && tools_arr[i][0])
                        ? tools_arr[i] : PI_WRITE_SCOPE_DEFAULT_TOOLS;
                    int fix_turns = turns[i] > 6 ? 6 : turns[i];
                    if (fix_turns < 2) fix_turns = 2;
                    bool ferr = false;
                    PiSubagentStats fst;
                    memset(&fst, 0, sizeof(fst));
                    char *fres = run_single_subagent_ex(
                        parent, fix_prompt.data, roles[i],
                        providers[i], models[i], thinkings[i],
                        tools_for_fix, fix_turns, timeouts[i],
                        NULL, NULL, 0, &fst, &ferr);
                    sb_free(&fix_prompt);

                    if (prev_scope) { setenv("PI_WRITE_SCOPE", prev_scope, 1); free(prev_scope); }
                    else unsetenv("PI_WRITE_SCOPE");

                    StrBuf comb;
                    sb_init(&comb);
                    if (results[i] && results[i][0]) sb_printf(&comb, "%s\n\n", results[i]);
                    sb_printf(&comb, "[batch_verify retry #%d (%s)]\n%s",
                        bvr + 1, !ferr ? "ok" : "err", fres ? fres : "");
                    free(fres);
                    free(results[i]);
                    results[i] = sb_take(&comb);
                    if (!ferr && !oks[i]) { oks[i] = true; ok_count++; if (err_count > 0) err_count--; }
                }
                for (size_t e = 0; e < ef_count; e++) free(err_files[e]);
                if (routed == 0) break;
            }
            if (bv_pass) {
                if (bv_rounds > 0) {
                    sb_printf(&batch_verify_summary, "\n\n[batch_verify PASS: %s (fixed in %d round%s)]",
                        batch_vcmd, bv_rounds, bv_rounds == 1 ? "" : "s");
                } else {
                    sb_printf(&batch_verify_summary, "\n\n[batch_verify PASS: %s]", batch_vcmd);
                }
            } else {
                batch_verify_failed = true;
                sb_printf(&batch_verify_summary, "\n\n[batch_verify FAIL after %d round%s: %s]\n",
                    bv_rounds, bv_rounds == 1 ? "" : "s", batch_vcmd);
                if (bv_out.data && bv_out.len > 0) {
                    size_t take = bv_out.len > 4000 ? 4000 : bv_out.len;
                    size_t start = bv_out.len - take;
                    sb_putn(&batch_verify_summary, bv_out.data + start, take);
                }
            }
            sb_free(&bv_out);
        }

        StrBuf merged;
        sb_init(&merged);
        bool any_err = batch_verify_failed;

        /* Read all batch stats up front while the per-worker arrays are still live
         * (the map-reduce path frees them before emitting its verbose line). */
        double ttft_sum = 0.0;
        size_t ttft_n = 0;
        double tok_sum = 0.0;
        size_t tok_n = 0;
        for (size_t i = 0; i < n; i++) {
            if (!oks[i]) continue;
            if (stats_arr[i].ttft_ms > 0) {
                ttft_sum += (double)stats_arr[i].ttft_ms;
                ttft_n++;
            }
            if (stats_arr[i].tok_per_sec > 0.0) {
                tok_sum += stats_arr[i].tok_per_sec;
                tok_n++;
            }
        }

        if (map_reduce) {
            /* 2-layer map-reduce: partition the n leaf workers into K squads and
             * run one parallel Squad Lead reducer per squad. Final output is the
             * K squad summaries only, plus the spill dir and overall counts. */
            size_t k = (n + eff_squad_size - 1) / eff_squad_size;
            char **squad_tasks = (char **)calloc(k, sizeof(char *));
            char **squad_results = (char **)calloc(k, sizeof(char *));
            bool *squad_oks = (bool *)calloc(k, sizeof(bool));
            if (!squad_tasks || !squad_results || !squad_oks) {
                free(squad_tasks); free(squad_results); free(squad_oks);
                sb_puts(&merged, "subagent map-reduce allocation failed");
                any_err = true;
            } else {
                for (size_t s = 0; s < k; s++) {
                    size_t start = s * eff_squad_size;
                    size_t count = n - start < eff_squad_size ? n - start : eff_squad_size;
                    squad_tasks[s] = build_squad_lead_task(
                        reduce_prompt, s, k, start, count, n,
                        roles, results, oks, spill_dir);
                }
                const char *reduce_thinking = NULL;
                if (reduce_model && strstr(reduce_model, "ultrafast") != NULL) {
                    reduce_thinking = "off";
                }
                size_t ok_squads = run_squad_leads(
                    parent, k, max_conc, squad_tasks,
                    reduce_provider, reduce_model, reduce_thinking,
                    reduce_tools, reduce_max_turns,
                    squad_results, squad_oks);
                (void)ok_squads;
                for (size_t s = 0; s < k; s++) {
                    if (s > 0) sb_puts(&merged, "\n\n");
                    sb_printf(&merged, "--- squad lead #%zu/%zu (%s) ---\n%s",
                        s + 1, k, squad_oks[s] ? "ok" : "err",
                        squad_results[s] ? squad_results[s] : "");
                }
                if (spill_dir[0]) {
                    sb_printf(&merged, "\n\n[spill dir: %s]", spill_dir);
                }
                sb_printf(&merged, "\n\n[map-reduce: %zu workers -> %zu squads, %zu/%zu ok]",
                    n, k, ok_count, n);
                for (size_t s = 0; s < k; s++) {
                    free(squad_tasks[s]);
                    free(squad_results[s]);
                }
                free(squad_tasks); free(squad_results); free(squad_oks);
            }
            for (size_t i = 0; i < n; i++) {
                pi_subagent_log_add_ex(&parent->subagent_log, roles[i], task_strs[i], oks[i], elapsed_arr[i], &stats_arr[i]);
                if (!oks[i]) any_err = true;
                free(task_strs[i]);
                free(roles[i]);
                free(providers[i]);
                free(models[i]);
                free(thinkings[i]);
                free(tools_arr[i]);
                free_write_paths(write_paths[i], write_path_counts[i]);
                free(results[i]);
            }
            if (parent->verbose) {
                fprintf(stderr,
                    "[subagent map-reduce: %zu workers -> %zu squads, %zu/%zu ok, wall=%lldms]\n",
                    n, k, ok_count, n, (long long)wall_ms);
            }
        } else {
            for (size_t i = 0; i < n; i++) {
                pi_subagent_log_add_ex(&parent->subagent_log, roles[i], task_strs[i], oks[i], elapsed_arr[i], &stats_arr[i]);
                if (!oks[i]) any_err = true;
                if (i > 0) sb_puts(&merged, "\n\n");
                sb_printf(&merged, "--- subagent #%zu (%s) ---\n%s", i + 1, roles[i], results[i] ? results[i] : "");
                free(task_strs[i]);
                free(roles[i]);
                free(providers[i]);
                free(models[i]);
                free(thinkings[i]);
                free(tools_arr[i]);
                free_write_paths(write_paths[i], write_path_counts[i]);
                free(results[i]);
            }
            if (parent->verbose) {
                double avg_ttft = ttft_n > 0 ? ttft_sum / (double)ttft_n : 0.0;
                double median_tps = 0.0;
                if (tok_n > 0) {
                    double *tok_vals = (double *)calloc(tok_n, sizeof(double));
                    if (tok_vals) {
                        size_t ti = 0;
                        for (size_t i = 0; i < n && ti < tok_n; i++) {
                            if (!oks[i]) continue;
                            if (stats_arr[i].tok_per_sec > 0.0) {
                                tok_vals[ti++] = stats_arr[i].tok_per_sec;
                            }
                        }
                        /* Insertion sort: tok_n <= PI_MAX_PARALLEL_SUBAGENTS (512). */
                        for (size_t si = 1; si < tok_n; si++) {
                            double v = tok_vals[si];
                            size_t sj = si;
                            while (sj > 0 && tok_vals[sj - 1] > v) {
                                tok_vals[sj] = tok_vals[sj - 1];
                                sj--;
                            }
                            tok_vals[sj] = v;
                        }
                        median_tps = (tok_n % 2 == 1)
                            ? tok_vals[tok_n / 2]
                            : (tok_vals[tok_n / 2 - 1] + tok_vals[tok_n / 2]) / 2.0;
                        free(tok_vals);
                    }
                }
                fprintf(stderr,
                    "[subagent batch: %zu/%zu ok, %zu err, wall=%lldms, avg_ttft=%lldms, median=%.0f tok/s, sum=%.0f tok/s]\n",
                    ok_count, n, err_count, (long long)wall_ms,
                    (long long)avg_ttft, median_tps, tok_sum);
            }
        }

        if (batch_verify_summary.len > 0) {
            sb_putn(&merged, batch_verify_summary.data, batch_verify_summary.len);
        }
        sb_free(&batch_verify_summary);
        free(batch_vcmd);

        for (size_t i = 0; i < n; i++) free(verify_cmds[i]);
        free(verify_cmds); free(verify_retries_arr);
        free(task_strs); free(roles); free(providers); free(models); free(thinkings); free(tools_arr);
        free(write_paths); free(write_path_counts);
        free(turns); free(timeouts);
        free(results); free(oks); free(elapsed_arr); free(stats_arr);
        free(reduce_prompt); free(reduce_model); free(reduce_provider); free(reduce_tools);

        if (any_err && is_error) *is_error = true;
        return sb_take(&merged);
    }

    const char *task = json_get_str(args, "task", NULL);
    const char *role = json_get_str(args, "role", "worker");
    const char *provider_opt = json_get_str(args, "provider", NULL);
    const char *model_opt = json_get_str(args, "model", NULL);
    const char *thinking_opt = json_get_str(args, "thinking", NULL);
    const char *tools_opt = json_get_str(args, "tools", NULL);
    const char *vcmd_opt = json_get_str(args, "verify_cmd", NULL);
    int vret_opt = (int)json_get_num(args, "verify_retries", 2);
    if (vret_opt < 0) vret_opt = 0;
    if (vret_opt > 3) vret_opt = 3;
    int max_turns = (int)json_get_num(args, "max_turns", 15);
    int single_timeout = (int)json_get_num(args, "timeout_ms", default_timeout);
    if (single_timeout < 1000) single_timeout = 1000;
    if (single_timeout > 600000) single_timeout = 600000;
    if (!task || !task[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("subagent requires 'task' string or 'tasks' array");
    }
    const char *eff_cwd = pi_agent_effective_cwd(parent);
    char *pf = build_preflight_from_json(parent, eff_cwd,
        json_obj_get(args, "preload_files"),
        json_obj_get(args, "context_symbols"));
    char *task_copy = NULL;
    if (pf) {
        StrBuf tf; sb_init(&tf);
        sb_puts(&tf, pf);
        sb_puts(&tf, task);
        task_copy = sb_take(&tf);
        free(pf);
    } else {
        task_copy = pi_strdup(task);
    }
    char *role_copy = pi_strdup(role && role[0] ? role : "worker");
    char *provider_copy = provider_opt ? pi_strdup(provider_opt) : NULL;
    char *model_copy = model_opt ? pi_strdup(model_opt) : NULL;
    char *thinking_copy = thinking_opt ? pi_strdup(thinking_opt) : NULL;
    char *tools_copy = tools_opt ? pi_strdup(tools_opt) : NULL;
    char *vcmd_copy = (vcmd_opt && vcmd_opt[0]) ? pi_strdup(vcmd_opt) : NULL;
    json_free(args);

    char *res = run_single_subagent_ex(parent, task_copy, role_copy, provider_copy, model_copy, thinking_copy, tools_copy, max_turns, single_timeout, NULL, vcmd_copy, vret_opt, NULL, is_error);
    free(vcmd_copy);
    free(task_copy);
    free(role_copy);
    free(provider_copy);
    free(model_copy);
    free(thinking_copy);
    free(tools_copy);
    return res;
}
