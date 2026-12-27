#include "tools.h"
#include "json.h"

#include <ctype.h>
#include <dirent.h>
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

static bool is_binary_buf(const char *buf, size_t len) {
    size_t check = len > 4096 ? 4096 : len;
    for (size_t i = 0; i < check; i++) {
        if (buf[i] == '\0') return true;
    }
    return false;
}

static bool should_skip_dir(const char *name) {
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, "node_modules") == 0 ||
           strcmp(name, "target") == 0 || strcmp(name, "dist") == 0 ||
           strcmp(name, ".next") == 0 || strcmp(name, "__pycache__") == 0;
}

static char *err_str(const char *fmt, const char *arg) {
    StrBuf sb;
    sb_init(&sb);
    sb_printf(&sb, fmt, arg ? arg : "");
    return sb_take(&sb);
}

/* ---------- read ---------- */
char *pi_tool_read(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *raw_path = json_get_str(args, "path", NULL);
    if (!raw_path || !raw_path[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameter 'path'");
    }
    int offset = (int)json_get_num(args, "offset", 1);
    int limit = (int)json_get_num(args, "limit", 2000);
    if (offset < 1) offset = 1;
    if (limit < 1) limit = 2000;

    char *full = pi_path_resolve(cwd, raw_path);
    json_free(args);

    if (pi_is_dir(full)) {
        char *r = err_str("'%s' is a directory; use ls instead", full);
        free(full);
        if (is_error) *is_error = true;
        return r;
    }

    size_t len = 0;
    char *content = pi_read_file(full, &len);
    if (!content) {
        char *r = err_str("cannot read file '%s'", full);
        free(full);
        if (is_error) *is_error = true;
        return r;
    }
    free(full);

    if (is_binary_buf(content, len)) {
        free(content);
        if (is_error) *is_error = true;
        return pi_strdup("binary file detected; refusing to dump raw bytes");
    }

    StrBuf out;
    sb_init(&out);
    int line_no = 1;
    int shown = 0;
    size_t i = 0;
    bool truncated = false;
    const size_t max_bytes = 50 * 1024;

    while (i < len) {
        size_t start = i;
        while (i < len && content[i] != '\n') i++;
        size_t line_len = i - start;
        if (i < len && content[i] == '\n') i++;

        if (line_no >= offset) {
            if (shown >= limit || out.len + line_len + 16 > max_bytes) {
                truncated = true;
                break;
            }
            sb_printf(&out, "%d: ", line_no);
            sb_putn(&out, content + start, line_len);
            sb_putc(&out, '\n');
            shown++;
        }
        line_no++;
    }
    free(content);

    if (truncated) {
        sb_printf(&out, "... (truncated at line %d; pass offset=%d to continue)\n", line_no, line_no);
    } else if (shown == 0 && offset > 1) {
        sb_printf(&out, "(offset %d is past end of file; total lines: %d)\n", offset, line_no - 1);
    }
    return sb_take(&out);
}

/* ---------- write ---------- */
char *pi_tool_write(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *raw_path = json_get_str(args, "path", NULL);
    const char *content = json_get_str(args, "content", NULL);
    if (!raw_path || !raw_path[0] || !content) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameters 'path' and 'content'");
    }

    char *full = pi_path_resolve(cwd, raw_path);
    size_t len = strlen(content);
    bool ok = pi_write_file(full, content, len);
    int lines = 0;
    for (size_t i = 0; i < len; i++) if (content[i] == '\n') lines++;
    if (len > 0 && content[len - 1] != '\n') lines++;

    StrBuf out;
    sb_init(&out);
    if (ok) {
        sb_printf(&out, "Wrote %zu bytes (%d lines) to %s", len, lines, full);
    } else {
        if (is_error) *is_error = true;
        sb_printf(&out, "Failed to write %s: %s", full, strerror(errno));
    }
    free(full);
    json_free(args);
    return sb_take(&out);
}

/* ---------- edit ---------- */
char *pi_tool_edit(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *raw_path = json_get_str(args, "path", NULL);
    const char *old_text = json_get_str(args, "old_text", NULL);
    if (!old_text) old_text = json_get_str(args, "oldText", NULL);
    const char *new_text = json_get_str(args, "new_text", NULL);
    if (!new_text) new_text = json_get_str(args, "newText", NULL);

    if (!raw_path || !raw_path[0] || !old_text || !new_text) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameters 'path', 'old_text', 'new_text'");
    }
    if (!old_text[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("'old_text' must not be empty");
    }

    char *full = pi_path_resolve(cwd, raw_path);
    size_t len = 0;
    char *content = pi_read_file(full, &len);
    if (!content) {
        char *r = err_str("cannot read file '%s'", full);
        free(full);
        json_free(args);
        if (is_error) *is_error = true;
        return r;
    }

    size_t old_len = strlen(old_text);
    size_t matches = 0;
    const char *first_match = NULL;
    const char *scan = content;
    while ((scan = strstr(scan, old_text)) != NULL) {
        if (!first_match) first_match = scan;
        matches++;
        scan += old_len;
    }

    if (matches == 0) {
        free(content); free(full); json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("edit failed: old_text not found in file");
    }
    if (matches > 1) {
        free(content); free(full); json_free(args);
        if (is_error) *is_error = true;
        StrBuf e; sb_init(&e);
        sb_printf(&e, "edit failed: old_text matched %zu times (must be unique; add more context)", matches);
        return sb_take(&e);
    }

    size_t prefix_len = (size_t)(first_match - content);
    size_t new_len = strlen(new_text);
    int start_line = 1;
    for (size_t i = 0; i < prefix_len; i++) if (content[i] == '\n') start_line++;

    StrBuf updated;
    sb_init(&updated);
    sb_putn(&updated, content, prefix_len);
    sb_putn(&updated, new_text, new_len);
    sb_putn(&updated, first_match + old_len, len - prefix_len - old_len);

    bool ok = pi_write_file(full, updated.data, updated.len);
    sb_free(&updated);
    free(content);

    StrBuf out;
    sb_init(&out);
    if (!ok) {
        if (is_error) *is_error = true;
        sb_printf(&out, "failed to write updated file %s", full);
    } else {
        sb_printf(&out, "Edited %s at line %d\n--- old\n%s\n+++ new\n%s", full, start_line, old_text, new_text);
    }
    free(full);
    json_free(args);
    return sb_take(&out);
}

/* ---------- bash ---------- */
char *pi_tool_bash(const char *cwd, const char *args_json, volatile sig_atomic_t *abort_flag, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *command = json_get_str(args, "command", NULL);
    int timeout_ms = (int)json_get_num(args, "timeout_ms", 30000);
    if (timeout_ms < 500) timeout_ms = 500;
    if (timeout_ms > 300000) timeout_ms = 300000;

    if (!command || !command[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameter 'command'");
    }

    char *cmd_copy = pi_strdup(command);
    json_free(args);

    int fds[2];
    if (pipe(fds) != 0) {
        free(cmd_copy);
        if (is_error) *is_error = true;
        return pi_strdup("pipe() failed");
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]); close(fds[1]);
        free(cmd_copy);
        if (is_error) *is_error = true;
        return pi_strdup("fork() failed");
    }
    if (pid == 0) {
        setpgid(0, 0);
        if (cwd && cwd[0]) { int cr = chdir(cwd); (void)cr; }
        dup2(fds[1], STDOUT_FILENO);
        dup2(fds[1], STDERR_FILENO);
        close(fds[0]);
        close(fds[1]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        execl("/bin/sh", "sh", "-c", cmd_copy, (char *)NULL);
        _exit(127);
    }

    free(cmd_copy);
    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);

    StrBuf cap;
    sb_init(&cap);
    int64_t deadline = pi_now_ms() + timeout_ms;
    bool timed_out = false;
    bool aborted = false;
    char buf[4096];

    for (;;) {
        if (abort_flag && *abort_flag) {
            kill(-pid, SIGKILL);
            aborted = true;
            break;
        }
        if (pi_now_ms() >= deadline) {
            kill(-pid, SIGKILL);
            timed_out = true;
            break;
        }
        struct pollfd pfd = { .fd = fds[0], .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 50);
        pi_fire_poll_tick();
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n;
            bool eof = false;
            while ((n = read(fds[0], buf, sizeof(buf))) > 0) {
                sb_putn(&cap, buf, (size_t)n);
            }
            if (n == 0) eof = true;
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) eof = true;
            if (eof) break;
        }
    }
    close(fds[0]);

    int wstatus = 0;
    waitpid(pid, &wstatus, 0);
    int exit_code = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1;

    const size_t max_out = 30 * 1024;
    StrBuf out;
    sb_init(&out);
    if (cap.len > max_out) {
        size_t head = 4096;
        size_t tail = max_out - head;
        sb_putn(&out, cap.data, head);
        sb_printf(&out, "\n... (truncated %zu bytes) ...\n", cap.len - max_out);
        sb_putn(&out, cap.data + cap.len - tail, tail);
    } else if (cap.len > 0) {
        sb_putn(&out, cap.data, cap.len);
    }
    sb_free(&cap);

    if (timed_out) {
        sb_printf(&out, "\n[timed out after %d ms]", timeout_ms);
        if (is_error) *is_error = true;
    } else if (aborted) {
        sb_puts(&out, "\n[aborted]");
        if (is_error) *is_error = true;
    } else if (exit_code != 0) {
        sb_printf(&out, "\n[exit code %d]", exit_code);
        if (is_error) *is_error = true;
    } else if (out.len == 0) {
        sb_puts(&out, "(no output)");
    }
    return sb_take(&out);
}

/* ---------- grep ---------- */
static void grep_walk(const char *root, const char *dir, const char *pattern, const char *glob, StrBuf *out, int *matches, int max_matches) {
    if (*matches >= max_matches) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *matches < max_matches) {
        if (should_skip_dir(ent->d_name)) continue;
        char *full = pi_path_join(dir, ent->d_name);
        struct stat st;
        if (lstat(full, &st) != 0) { free(full); continue; }
        if (S_ISDIR(st.st_mode)) {
            grep_walk(root, full, pattern, glob, out, matches, max_matches);
        } else if (S_ISREG(st.st_mode) && st.st_size <= 2 * 1024 * 1024) {
            if (glob && glob[0] && !pi_glob_match(glob, ent->d_name)) {
                free(full);
                continue;
            }
            size_t len = 0;
            char *txt = pi_read_file(full, &len);
            if (txt && !is_binary_buf(txt, len)) {
                const char *rel = full;
                size_t rl = strlen(root);
                if (pi_starts_with(full, root) && full[rl] == '/') rel = full + rl + 1;
                int line_no = 1;
                size_t i = 0;
                while (i < len && *matches < max_matches) {
                    size_t start = i;
                    while (i < len && txt[i] != '\n') i++;
                    char *line = pi_strndup(txt + start, i - start);
                    if (i < len && txt[i] == '\n') i++;
                    if (line && pi_icontains(line, pattern)) {
                        if (strlen(line) > 220) line[220] = '\0';
                        sb_printf(out, "%s:%d:%s\n", rel, line_no, line);
                        (*matches)++;
                    }
                    free(line);
                    line_no++;
                }
            }
            free(txt);
        }
        free(full);
    }
    closedir(d);
}

char *pi_tool_grep(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *pattern = json_get_str(args, "pattern", NULL);
    const char *path = json_get_str(args, "path", ".");
    const char *glob = json_get_str(args, "glob", NULL);
    if (!pattern || !pattern[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("missing required parameter 'pattern'");
    }
    char *root = pi_path_resolve(cwd, path);
    StrBuf out;
    sb_init(&out);
    int matches = 0;
    grep_walk(root, root, pattern, glob, &out, &matches, 200);
    if (matches == 0) sb_puts(&out, "(no matches)");
    else if (matches >= 200) sb_puts(&out, "... (capped at 200 matches)\n");
    free(root);
    json_free(args);
    return sb_take(&out);
}

/* ---------- find ---------- */
static void find_walk(const char *root, const char *dir, const char *pattern, StrBuf *out, int *found, int max_found) {
    if (*found >= max_found) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *found < max_found) {
        if (should_skip_dir(ent->d_name)) continue;
        char *full = pi_path_join(dir, ent->d_name);
        struct stat st;
        if (lstat(full, &st) != 0) { free(full); continue; }
        const char *rel = full;
        size_t rl = strlen(root);
        if (pi_starts_with(full, root) && full[rl] == '/') rel = full + rl + 1;
        if (S_ISDIR(st.st_mode)) {
            find_walk(root, full, pattern, out, found, max_found);
        } else {
            bool match = !pattern || !pattern[0] ||
                         pi_glob_match(pattern, ent->d_name) ||
                         pi_icontains(rel, pattern);
            if (match) {
                sb_printf(out, "%s\n", rel);
                (*found)++;
            }
        }
        free(full);
    }
    closedir(d);
}

char *pi_tool_find(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *pattern = json_get_str(args, "pattern", "");
    const char *path = json_get_str(args, "path", ".");
    char *root = pi_path_resolve(cwd, path);
    StrBuf out;
    sb_init(&out);
    int found = 0;
    find_walk(root, root, pattern, &out, &found, 300);
    if (found == 0) sb_puts(&out, "(no matching files)");
    else if (found >= 300) sb_puts(&out, "... (capped at 300 files)\n");
    free(root);
    json_free(args);
    return sb_take(&out);
}

/* ---------- ls ---------- */
static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

char *pi_tool_ls(const char *cwd, const char *args_json, bool *is_error) {
    if (is_error) *is_error = false;
    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) { if (is_error) *is_error = true; return pi_strdup(jerr); }

    const char *path = json_get_str(args, "path", ".");
    char *dir = pi_path_resolve(cwd, path);
    json_free(args);

    DIR *d = opendir(dir);
    if (!d) {
        char *r = err_str("cannot open directory '%s'", dir);
        free(dir);
        if (is_error) *is_error = true;
        return r;
    }

    char **names = NULL;
    size_t count = 0, cap = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 32;
            char **nn = (char **)realloc(names, ncap * sizeof(char *));
            if (!nn) break;
            names = nn;
            cap = ncap;
        }
        names[count++] = pi_strdup(ent->d_name);
    }
    closedir(d);

    if (count > 1) qsort(names, count, sizeof(char *), cmp_str_ptr);

    StrBuf out;
    sb_init(&out);
    for (size_t i = 0; i < count; i++) {
        char *full = pi_path_join(dir, names[i]);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            sb_printf(&out, "%s/\n", names[i]);
        } else if (stat(full, &st) == 0) {
            if (st.st_size >= 1024 * 1024)
                sb_printf(&out, "%s (%.1f MB)\n", names[i], (double)st.st_size / (1024.0 * 1024.0));
            else if (st.st_size >= 1024)
                sb_printf(&out, "%s (%.1f KB)\n", names[i], (double)st.st_size / 1024.0);
            else
                sb_printf(&out, "%s (%lld B)\n", names[i], (long long)st.st_size);
        } else {
            sb_printf(&out, "%s\n", names[i]);
        }
        free(full);
        free(names[i]);
    }
    free(names);
    free(dir);
    if (out.len == 0) sb_puts(&out, "(empty directory)");
    return sb_take(&out);
}

/* ---------- Registry ---------- */
static const PiToolDef kBuiltinTools[] = {
    {
        "read",
        "Read a text file with 1-indexed line numbers.",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path to file\"},\"offset\":{\"type\":\"integer\",\"description\":\"1-indexed start line\"},\"limit\":{\"type\":\"integer\",\"description\":\"Max lines to read\"}},\"required\":[\"path\"]}"
    },
    {
        "write",
        "Create or overwrite a file, creating parent directories if needed.",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path to file\"},\"content\":{\"type\":\"string\",\"description\":\"Full file content\"}},\"required\":[\"path\",\"content\"]}"
    },
    {
        "edit",
        "Replace an exact unique substring in a file.",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Path to file\"},\"old_text\":{\"type\":\"string\",\"description\":\"Exact unique text to replace\"},\"new_text\":{\"type\":\"string\",\"description\":\"Replacement text\"}},\"required\":[\"path\",\"old_text\",\"new_text\"]}"
    },
    {
        "bash",
        "Execute a shell command in the working directory and capture stdout/stderr.",
        "{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\",\"description\":\"Shell command to run\"},\"timeout_ms\":{\"type\":\"integer\",\"description\":\"Timeout in ms (default 30000)\"}},\"required\":[\"command\"]}"
    },
    {
        "grep",
        "Search files recursively for a case-insensitive substring.",
        "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\",\"description\":\"Substring to search for\"},\"path\":{\"type\":\"string\",\"description\":\"Directory to search\"},\"glob\":{\"type\":\"string\",\"description\":\"Optional filename glob filter\"}},\"required\":[\"pattern\"]}"
    },
    {
        "find",
        "Find files recursively by glob or substring.",
        "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\",\"description\":\"Glob or substring\"},\"path\":{\"type\":\"string\",\"description\":\"Directory to search\"}}}"
    },
    {
        "ls",
        "List directory contents sorted alphabetically.",
        "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Directory to list\"}}}"
    }
};

PiToolDef *pi_tools_build_defs(const PiExtRuntime *rt, size_t *out_count) {
    size_t bn = sizeof(kBuiltinTools) / sizeof(kBuiltinTools[0]);
    size_t en = rt ? rt->tool_count : 0;
    size_t total = bn + en;
    PiToolDef *defs = (PiToolDef *)calloc(total, sizeof(PiToolDef));
    if (!defs) { if (out_count) *out_count = 0; return NULL; }
    for (size_t i = 0; i < bn; i++) defs[i] = kBuiltinTools[i];
    for (size_t i = 0; i < en; i++) {
        defs[bn + i].name = rt->tools[i].name;
        defs[bn + i].description = rt->tools[i].description;
        defs[bn + i].parameters_json_schema = rt->tools[i].parameters_json_schema;
    }
    if (out_count) *out_count = total;
    return defs;
}

void pi_tools_free_defs(PiToolDef *defs) {
    free(defs);
}

char *pi_tools_execute(
    const char *cwd,
    const PiExtRuntime *rt,
    const char *tool_name,
    const char *args_json,
    volatile sig_atomic_t *abort_flag,
    bool *is_error_out
) {
    if (!tool_name) {
        if (is_error_out) *is_error_out = true;
        return pi_strdup("missing tool name");
    }
    if (strcmp(tool_name, "read") == 0) return pi_tool_read(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "write") == 0) return pi_tool_write(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "edit") == 0) return pi_tool_edit(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "bash") == 0) return pi_tool_bash(cwd, args_json, abort_flag, is_error_out);
    if (strcmp(tool_name, "grep") == 0) return pi_tool_grep(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "find") == 0) return pi_tool_find(cwd, args_json, is_error_out);
    if (strcmp(tool_name, "ls") == 0) return pi_tool_ls(cwd, args_json, is_error_out);

    if (rt) {
        for (size_t i = 0; i < rt->tool_count; i++) {
            if (rt->tools[i].name && strcmp(rt->tools[i].name, tool_name) == 0) {
                char *res = rt->tools[i].execute(args_json ? args_json : "{}", rt->tools[i].userdata, is_error_out);
                return res ? res : pi_strdup("(empty tool result)");
            }
        }
    }
    if (is_error_out) *is_error_out = true;
    return err_str("unknown tool '%s'", tool_name);
}
