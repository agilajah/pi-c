#include "pi_ext.h"
#include "../src/http.h"
#include "../src/json.h"
#include "../src/str.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile sig_atomic_t *g_web_abort = NULL;

static bool web_is_offline(void) {
    const char *v = getenv("PI_OFFLINE");
    if (!v || !v[0]) return false;
    return strcmp(v, "1") == 0 || pi_strcasecmp(v, "true") == 0;
}

static bool is_valid_http_url(const char *url) {
    if (!url || !url[0]) return false;
    if (!pi_starts_with(url, "http://") && !pi_starts_with(url, "https://")) return false;
    for (const char *p = url; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c == 0x7f) return false;
    }
    return true;
}

static char *url_encode(const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    StrBuf sb;
    sb_init(&sb);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            sb_putc(&sb, (char)c);
        } else {
            sb_putc(&sb, '%');
            sb_putc(&sb, hex[(c >> 4) & 0x0f]);
            sb_putc(&sb, hex[c & 0x0f]);
        }
    }
    return sb_take(&sb);
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *url_decode(const char *s) {
    StrBuf sb;
    sb_init(&sb);
    for (const char *p = s ? s : ""; *p; p++) {
        if (*p == '+') {
            sb_putc(&sb, ' ');
        } else if (*p == '%' && p[1] && p[2]) {
            int hi = hex_val(p[1]);
            int lo = hex_val(p[2]);
            if (hi >= 0 && lo >= 0) {
                sb_putc(&sb, (char)((hi << 4) | lo));
                p += 2;
            } else {
                sb_putc(&sb, *p);
            }
        } else {
            sb_putc(&sb, *p);
        }
    }
    return sb_take(&sb);
}

static void sb_append_utf8(StrBuf *sb, unsigned long cp) {
    if (cp == 0 || cp > 0x10ffffUL) return;
    if (cp < 0x80UL) {
        sb_putc(sb, (char)cp);
    } else if (cp < 0x800UL) {
        sb_putc(sb, (char)(0xc0 | (cp >> 6)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000UL) {
        sb_putc(sb, (char)(0xe0 | (cp >> 12)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3f)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3f)));
    } else {
        sb_putc(sb, (char)(0xf0 | (cp >> 18)));
        sb_putc(sb, (char)(0x80 | ((cp >> 12) & 0x3f)));
        sb_putc(sb, (char)(0x80 | ((cp >> 6) & 0x3f)));
        sb_putc(sb, (char)(0x80 | (cp & 0x3f)));
    }
}

static bool ci_starts_at(const char *s, size_t rem, const char *lit) {
    size_t n = strlen(lit);
    if (rem < n) return false;
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i])) return false;
    }
    return true;
}

static size_t decode_entity(const char *s, size_t rem, StrBuf *out) {
    size_t max_scan = rem < 12 ? rem : 12;
    size_t semi = 0;
    for (size_t i = 1; i < max_scan; i++) {
        if (s[i] == ';') { semi = i; break; }
        if (s[i] == '&' || s[i] == '<' || isspace((unsigned char)s[i])) break;
    }
    if (semi == 0) {
        sb_putc(out, '&');
        return 1;
    }
    char ent[16];
    if (semi - 1 >= sizeof(ent)) {
        sb_putc(out, '&');
        return 1;
    }
    memcpy(ent, s + 1, semi - 1);
    ent[semi - 1] = '\0';

    if (strcmp(ent, "amp") == 0) sb_putc(out, '&');
    else if (strcmp(ent, "lt") == 0) sb_putc(out, '<');
    else if (strcmp(ent, "gt") == 0) sb_putc(out, '>');
    else if (strcmp(ent, "quot") == 0) sb_putc(out, '"');
    else if (strcmp(ent, "apos") == 0 || strcmp(ent, "#39") == 0) sb_putc(out, '\'');
    else if (strcmp(ent, "nbsp") == 0) sb_putc(out, ' ');
    else if (ent[0] == '#' && (ent[1] == 'x' || ent[1] == 'X')) {
        char *ep = NULL;
        unsigned long cp = strtoul(ent + 2, &ep, 16);
        if (ep && *ep == '\0') sb_append_utf8(out, cp);
        else sb_putn(out, s, semi + 1);
    } else if (ent[0] == '#') {
        char *ep = NULL;
        unsigned long cp = strtoul(ent + 1, &ep, 10);
        if (ep && *ep == '\0') sb_append_utf8(out, cp);
        else sb_putn(out, s, semi + 1);
    } else {
        sb_putn(out, s, semi + 1);
    }
    return semi + 1;
}

static bool tag_is(const char *name, const char *target) {
    return pi_strcasecmp(name, target) == 0;
}

static bool tag_is_block(const char *name) {
    return tag_is(name, "p") || tag_is(name, "div") || tag_is(name, "br") ||
           tag_is(name, "tr") || tag_is(name, "section") || tag_is(name, "article") ||
           tag_is(name, "header") || tag_is(name, "footer") || tag_is(name, "pre") ||
           tag_is(name, "blockquote") || tag_is(name, "hr");
}

static bool tag_is_heading(const char *name) {
    return (name[0] == 'h' || name[0] == 'H') &&
           name[1] >= '1' && name[1] <= '6' && name[2] == '\0';
}

static bool tag_is_skip(const char *name) {
    return tag_is(name, "script") || tag_is(name, "style") ||
           tag_is(name, "noscript") || tag_is(name, "svg");
}

static void sb_ensure_newline(StrBuf *sb) {
    if (sb->len == 0) return;
    if (sb->data[sb->len - 1] != '\n') sb_putc(sb, '\n');
}

static char *html_to_readable_text(const char *html, size_t len) {
    StrBuf raw;
    sb_init(&raw);

    size_t i = 0;
    const char *skip_end_tag = NULL;

    while (i < len) {
        if (skip_end_tag) {
            if (html[i] == '<' && ci_starts_at(html + i, len - i, skip_end_tag)) {
                const char *gt = (const char *)memchr(html + i, '>', len - i);
                i = gt ? (size_t)(gt - html) + 1 : len;
                skip_end_tag = NULL;
                continue;
            }
            i++;
            continue;
        }

        if (html[i] == '<') {
            if (len - i >= 4 && memcmp(html + i, "<!--", 4) == 0) {
                const char *p = html + i + 4;
                const char *end = NULL;
                while ((size_t)(p - html) + 3 <= len) {
                    if (p[0] == '-' && p[1] == '-' && p[2] == '>') { end = p + 3; break; }
                    p++;
                }
                i = end ? (size_t)(end - html) : len;
                continue;
            }

            size_t j = i + 1;
            bool closing = false;
            if (j < len && html[j] == '/') { closing = true; j++; }
            while (j < len && isspace((unsigned char)html[j])) j++;
            char name[32];
            size_t nl = 0;
            while (j < len && (isalnum((unsigned char)html[j]) || html[j] == '-' || html[j] == '_')) {
                if (nl + 1 < sizeof(name)) name[nl++] = html[j];
                j++;
            }
            name[nl] = '\0';

            const char *gt = (const char *)memchr(html + i, '>', len - i);
            size_t next_i = gt ? (size_t)(gt - html) + 1 : len;

            if (!closing && tag_is_skip(name)) {
                if (tag_is(name, "script")) skip_end_tag = "</script";
                else if (tag_is(name, "style")) skip_end_tag = "</style";
                else if (tag_is(name, "noscript")) skip_end_tag = "</noscript";
                else if (tag_is(name, "svg")) skip_end_tag = "</svg";
                i = next_i;
                continue;
            }

            if (tag_is_heading(name)) {
                sb_ensure_newline(&raw);
                if (!closing) sb_puts(&raw, "## ");
            } else if (tag_is(name, "li")) {
                sb_ensure_newline(&raw);
                if (!closing) sb_puts(&raw, "- ");
            } else if (tag_is_block(name)) {
                sb_ensure_newline(&raw);
            }
            i = next_i;
            continue;
        }

        if (html[i] == '&') {
            i += decode_entity(html + i, len - i, &raw);
            continue;
        }

        sb_putc(&raw, html[i++]);
    }

    /* Collapse horizontal whitespace and limit consecutive newlines to 2. */
    StrBuf out;
    sb_init(&out);
    int nl_run = 0;
    bool pending_space = false;
    bool line_has_content = false;

    for (size_t k = 0; k < raw.len; k++) {
        unsigned char c = (unsigned char)raw.data[k];
        if (c == '\r') continue;
        if (c == '\n') {
            pending_space = false;
            line_has_content = false;
            if (out.len > 0 && nl_run < 2) {
                sb_putc(&out, '\n');
                nl_run++;
            }
        } else if (c == ' ' || c == '\t' || c == '\f' || c == '\v') {
            if (line_has_content) pending_space = true;
        } else {
            if (pending_space) {
                sb_putc(&out, ' ');
                pending_space = false;
            }
            sb_putc(&out, (char)c);
            nl_run = 0;
            line_has_content = true;
        }
    }
    sb_free(&raw);

    char *res = sb_take(&out);
    return pi_trim_inplace(res);
}

static bool looks_like_html(const char *s, size_t len) {
    size_t scan = len < 512 ? len : 512;
    size_t i = 0;
    while (i < scan && isspace((unsigned char)s[i])) i++;
    if (i < scan && s[i] == '<') {
        if (ci_starts_at(s + i, len - i, "<!doctype html") ||
            ci_starts_at(s + i, len - i, "<html") ||
            ci_starts_at(s + i, len - i, "<head") ||
            ci_starts_at(s + i, len - i, "<body") ||
            ci_starts_at(s + i, len - i, "<div") ||
            ci_starts_at(s + i, len - i, "<main") ||
            ci_starts_at(s + i, len - i, "<article") ||
            ci_starts_at(s + i, len - i, "<p")) {
            return true;
        }
    }
    for (size_t k = 0; k + 6 < scan; k++) {
        if (s[k] == '<' && (ci_starts_at(s + k, len - k, "<html") || ci_starts_at(s + k, len - k, "<body"))) {
            return true;
        }
    }
    return false;
}

static char *web_fetch_execute(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;

    if (web_is_offline()) {
        if (is_error) *is_error = true;
        return pi_strdup("web_fetch is disabled in offline mode (PI_OFFLINE=1).");
    }

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) {
        if (is_error) *is_error = true;
        return pi_strdup(jerr);
    }

    const char *url = json_get_str(args, "url", NULL);
    int max_chars = (int)json_get_num(args, "max_chars", 20000);
    bool raw = json_get_bool(args, "raw", false);
    if (max_chars < 256) max_chars = 256;
    if (max_chars > 100000) max_chars = 100000;

    if (!is_valid_http_url(url)) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("web_fetch requires a valid http:// or https:// URL without spaces or control characters.");
    }

    char *url_copy = pi_strdup(url);
    json_free(args);

    const char *headers[] = {
        "User-Agent: pi-c/0.1",
        "Accept: text/markdown, text/plain, text/html;q=0.9, application/json;q=0.8",
        NULL
    };

    StrBuf resp, err;
    sb_init(&resp);
    sb_init(&err);
    int status = 0;
    bool ok = http_get_json(url_copy, headers, &resp, g_web_abort, &status, &err);
    if (!ok) {
        if (is_error) *is_error = true;
        StrBuf msg;
        sb_init(&msg);
        sb_printf(&msg, "web_fetch failed for %s: %s", url_copy, err.len ? err.data : "request failed");
        free(url_copy);
        sb_free(&resp);
        sb_free(&err);
        return sb_take(&msg);
    }
    sb_free(&err);

    char *body = NULL;
    if (!raw && resp.data && looks_like_html(resp.data, resp.len)) {
        body = html_to_readable_text(resp.data, resp.len);
        sb_free(&resp);
    } else {
        body = sb_take(&resp);
    }

    size_t blen = strlen(body);
    bool truncated = false;
    if (blen > (size_t)max_chars) {
        body[max_chars] = '\0';
        truncated = true;
    }

    StrBuf out;
    sb_init(&out);
    sb_printf(&out, "URL: %s (HTTP %d)\n\n%s", url_copy, status, body);
    if (truncated) {
        sb_printf(&out, "\n\n... (truncated at %d chars)", max_chars);
    }
    free(url_copy);
    free(body);
    return sb_take(&out);
}

static void format_search_item(StrBuf *out, int idx, const char *title, const char *url, const char *snippet) {
    sb_printf(out, "%d. **%s**\n", idx, (title && title[0]) ? title : "(untitled)");
    if (url && url[0]) sb_printf(out, "   %s\n", url);
    if (snippet && snippet[0]) sb_printf(out, "   %s\n", snippet);
    sb_putc(out, '\n');
}

static char *parse_json_search_results(const char *json_text, int max_count) {
    char jerr[128];
    JsonVal *root = json_parse(json_text, jerr, sizeof(jerr));
    if (!root) return NULL;

    JsonVal *results = NULL;
    if (root->type == JSON_ARR) {
        results = root;
    } else if (root->type == JSON_OBJ) {
        results = json_obj_get(root, "results");
        if (!results || results->type != JSON_ARR) {
            JsonVal *web = json_obj_get(root, "web");
            if (web && web->type == JSON_OBJ) {
                results = json_obj_get(web, "results");
            }
        }
    }

    if (!results || results->type != JSON_ARR) {
        json_free(root);
        return NULL;
    }

    StrBuf out;
    sb_init(&out);
    size_t n = json_arr_len(results);
    int emitted = 0;
    for (size_t i = 0; i < n && emitted < max_count; i++) {
        JsonVal *it = json_arr_get(results, i);
        if (!it || it->type != JSON_OBJ) continue;
        const char *title = json_get_str(it, "title", "");
        const char *url = json_get_str(it, "url", "");
        const char *snip = json_get_str(it, "content", NULL);
        if (!snip || !snip[0]) snip = json_get_str(it, "description", NULL);
        if (!snip || !snip[0]) snip = json_get_str(it, "snippet", NULL);
        if (!snip || !snip[0]) snip = json_get_str(it, "text", "");
        emitted++;
        char *clean_snip = html_to_readable_text(snip, strlen(snip));
        if (strlen(clean_snip) > 400) clean_snip[400] = '\0';
        format_search_item(&out, emitted, title, url, clean_snip);
        free(clean_snip);
    }
    json_free(root);
    if (emitted == 0) {
        sb_free(&out);
        return pi_strdup("No search results found.");
    }
    return sb_take(&out);
}

static char *unwrap_ddg_href(const char *raw_href) {
    char *decoded_ent = html_to_readable_text(raw_href, strlen(raw_href));
    const char *uddg = strstr(decoded_ent, "uddg=");
    if (uddg) {
        uddg += 5;
        const char *amp = strchr(uddg, '&');
        char *enc = amp ? pi_strndup(uddg, (size_t)(amp - uddg)) : pi_strdup(uddg);
        char *res = url_decode(enc);
        free(enc);
        free(decoded_ent);
        return res;
    }
    if (pi_starts_with(decoded_ent, "//")) {
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, "https:");
        sb_puts(&sb, decoded_ent);
        free(decoded_ent);
        return sb_take(&sb);
    }
    return decoded_ent;
}

static char *parse_ddg_html(const char *html, int max_count) {
    StrBuf out;
    sb_init(&out);
    const char *p = html ? html : "";
    int emitted = 0;

    while (*p && emitted < max_count) {
        const char *cls = strstr(p, "result__a");
        if (!cls) break;

        /* Walk backwards to the start of the enclosing <a> tag. */
        const char *a_start = cls;
        while (a_start > p && *a_start != '<') a_start--;
        const char *a_gt = strchr(cls, '>');
        if (!a_gt) break;
        const char *a_end = strstr(a_gt + 1, "</a>");
        if (!a_end) break;

        char *href = pi_strdup("");
        const char *hp = a_start;
        while (hp < a_gt) {
            if (ci_starts_at(hp, (size_t)(a_gt - hp), "href=")) {
                hp += 5;
                char q = 0;
                if (*hp == '"' || *hp == '\'') q = *hp++;
                const char *hstart = hp;
                while (hp < a_gt && (q ? *hp != q : !isspace((unsigned char)*hp))) hp++;
                char *raw_h = pi_strndup(hstart, (size_t)(hp - hstart));
                free(href);
                href = unwrap_ddg_href(raw_h);
                free(raw_h);
                break;
            }
            hp++;
        }

        char *raw_title = pi_strndup(a_gt + 1, (size_t)(a_end - (a_gt + 1)));
        char *title = html_to_readable_text(raw_title, strlen(raw_title));
        free(raw_title);

        /* Look ahead for result__snippet before the next result__a. */
        const char *next_res = strstr(a_end + 4, "result__a");
        const char *snip_cls = strstr(a_end + 4, "result__snippet");
        char *snippet = pi_strdup("");
        if (snip_cls && (!next_res || snip_cls < next_res)) {
            const char *s_gt = strchr(snip_cls, '>');
            if (s_gt) {
                const char *s_end = strstr(s_gt + 1, "</a>");
                const char *s_div = strstr(s_gt + 1, "</div>");
                const char *s_span = strstr(s_gt + 1, "</span>");
                const char *pick = s_end;
                if (s_div && (!pick || s_div < pick)) pick = s_div;
                if (s_span && (!pick || s_span < pick)) pick = s_span;
                if (pick) {
                    char *raw_s = pi_strndup(s_gt + 1, (size_t)(pick - (s_gt + 1)));
                    free(snippet);
                    snippet = html_to_readable_text(raw_s, strlen(raw_s));
                    free(raw_s);
                }
            }
        }

        emitted++;
        format_search_item(&out, emitted, title, href, snippet);
        free(title);
        free(href);
        free(snippet);
        p = a_end + 4;
    }

    if (emitted == 0) {
        sb_free(&out);
        return pi_strdup("No search results found.");
    }
    return sb_take(&out);
}

static char *web_search_execute(const char *args_json, void *userdata, bool *is_error) {
    (void)userdata;
    if (is_error) *is_error = false;

    if (web_is_offline()) {
        if (is_error) *is_error = true;
        return pi_strdup("web_search is disabled in offline mode (PI_OFFLINE=1).");
    }

    char jerr[128];
    JsonVal *args = json_parse(args_json && args_json[0] ? args_json : "{}", jerr, sizeof(jerr));
    if (!args) {
        if (is_error) *is_error = true;
        return pi_strdup(jerr);
    }

    const char *query = json_get_str(args, "query", NULL);
    int count = (int)json_get_num(args, "count", 5);
    const char *prov_arg = json_get_str(args, "provider", "auto");
    if (count < 1) count = 1;
    if (count > 10) count = 10;

    if (!query || !query[0]) {
        json_free(args);
        if (is_error) *is_error = true;
        return pi_strdup("web_search requires a non-empty 'query'.");
    }

    char *q_copy = pi_strdup(query);
    char *prov = pi_strdup(prov_arg && prov_arg[0] ? prov_arg : "auto");
    json_free(args);

    const char *override_url = getenv("PI_WEB_SEARCH_URL");
    const char *tavily_key = getenv("TAVILY_API_KEY");
    const char *brave_key = getenv("BRAVE_API_KEY");
    const char *exa_key = getenv("EXA_API_KEY");

    StrBuf resp, err;
    sb_init(&resp);
    sb_init(&err);
    int status = 0;
    bool ok = false;
    bool expect_ddg = false;
    char *used_backend = NULL;

    if (override_url && override_url[0]) {
        char *enc = url_encode(q_copy);
        StrBuf url;
        sb_init(&url);
        sb_printf(&url, "%s%sq=%s&count=%d", override_url, strchr(override_url, '?') ? "&" : "?", enc, count);
        free(enc);
        const char *headers[] = { "User-Agent: pi-c/0.1", NULL };
        ok = http_get_json(url.data, headers, &resp, g_web_abort, &status, &err);
        sb_free(&url);
        used_backend = pi_strdup("custom");
    } else if (strcmp(prov, "tavily") == 0 || (strcmp(prov, "auto") == 0 && tavily_key && tavily_key[0])) {
        if (!tavily_key || !tavily_key[0]) {
            if (is_error) *is_error = true;
            free(q_copy); free(prov); sb_free(&resp); sb_free(&err);
            return pi_strdup("TAVILY_API_KEY is not set.");
        }
        StrBuf body;
        sb_init(&body);
        sb_puts(&body, "{\"api_key\":");
        json_write_escaped(&body, tavily_key);
        sb_puts(&body, ",\"query\":");
        json_write_escaped(&body, q_copy);
        sb_printf(&body, ",\"max_results\":%d}", count);
        const char *headers[] = { "Content-Type: application/json", "User-Agent: pi-c/0.1", NULL };
        ok = http_post_json("https://api.tavily.com/search", headers, body.data, &resp, g_web_abort, &status, &err);
        sb_free(&body);
        used_backend = pi_strdup("tavily");
    } else if (strcmp(prov, "brave") == 0 || (strcmp(prov, "auto") == 0 && brave_key && brave_key[0])) {
        if (!brave_key || !brave_key[0]) {
            if (is_error) *is_error = true;
            free(q_copy); free(prov); sb_free(&resp); sb_free(&err);
            return pi_strdup("BRAVE_API_KEY is not set.");
        }
        char *enc = url_encode(q_copy);
        StrBuf url, tok_hdr;
        sb_init(&url);
        sb_init(&tok_hdr);
        sb_printf(&url, "https://api.search.brave.com/res/v1/web/search?q=%s&count=%d", enc, count);
        sb_printf(&tok_hdr, "X-Subscription-Token: %s", brave_key);
        free(enc);
        const char *headers[] = { tok_hdr.data, "Accept: application/json", "User-Agent: pi-c/0.1", NULL };
        ok = http_get_json(url.data, headers, &resp, g_web_abort, &status, &err);
        sb_free(&url);
        sb_free(&tok_hdr);
        used_backend = pi_strdup("brave");
    } else if (strcmp(prov, "exa") == 0 || (strcmp(prov, "auto") == 0 && exa_key && exa_key[0])) {
        if (!exa_key || !exa_key[0]) {
            if (is_error) *is_error = true;
            free(q_copy); free(prov); sb_free(&resp); sb_free(&err);
            return pi_strdup("EXA_API_KEY is not set.");
        }
        StrBuf body, key_hdr;
        sb_init(&body);
        sb_init(&key_hdr);
        sb_puts(&body, "{\"query\":");
        json_write_escaped(&body, q_copy);
        sb_printf(&body, ",\"numResults\":%d,\"contents\":{\"text\":true}}", count);
        sb_printf(&key_hdr, "x-api-key: %s", exa_key);
        const char *headers[] = { key_hdr.data, "Content-Type: application/json", "User-Agent: pi-c/0.1", NULL };
        ok = http_post_json("https://api.exa.ai/search", headers, body.data, &resp, g_web_abort, &status, &err);
        sb_free(&body);
        sb_free(&key_hdr);
        used_backend = pi_strdup("exa");
    } else {
        char *enc = url_encode(q_copy);
        StrBuf url;
        sb_init(&url);
        sb_printf(&url, "https://html.duckduckgo.com/html/?q=%s", enc);
        free(enc);
        const char *headers[] = { "User-Agent: Mozilla/5.0 pi-c/0.1", "Accept: text/html", NULL };
        ok = http_get_json(url.data, headers, &resp, g_web_abort, &status, &err);
        sb_free(&url);
        expect_ddg = true;
        used_backend = pi_strdup("ddg");
    }

    if (!ok) {
        if (is_error) *is_error = true;
        StrBuf msg;
        sb_init(&msg);
        sb_printf(&msg, "web_search (%s) failed: %s", used_backend, err.len ? err.data : "request failed");
        free(used_backend); free(q_copy); free(prov);
        sb_free(&resp); sb_free(&err);
        return sb_take(&msg);
    }
    sb_free(&err);

    char *formatted = NULL;
    const char *rtext = resp.data ? resp.data : "";
    while (*rtext && isspace((unsigned char)*rtext)) rtext++;
    if (!expect_ddg && (*rtext == '{' || *rtext == '[')) {
        formatted = parse_json_search_results(rtext, count);
    }
    if (!formatted) {
        formatted = parse_ddg_html(resp.data ? resp.data : "", count);
    }
    sb_free(&resp);

    StrBuf out;
    sb_init(&out);
    sb_printf(&out, "Search results for \"%s\" (%s):\n\n%s", q_copy, used_backend, formatted);
    free(formatted);
    free(used_backend);
    free(q_copy);
    free(prov);
    return sb_take(&out);
}

static void web_on_session_start(PiExtContext *ctx, void *userdata) {
    (void)userdata;
    if (ctx) g_web_abort = ctx->abort_flag;
}

static int fetch_cmd(const char *args, void *userdata) {
    (void)userdata;
    if (!args || !args[0]) {
        printf("Usage: /fetch <url>\n");
        return 0;
    }
    StrBuf j;
    sb_init(&j);
    sb_puts(&j, "{\"url\":");
    json_write_escaped(&j, args);
    sb_putc(&j, '}');
    bool err = false;
    char *r = web_fetch_execute(j.data, NULL, &err);
    sb_free(&j);
    printf("%s\n", r);
    free(r);
    return err ? 1 : 0;
}

PI_EXTENSION(web_tools) {
    api->set_metadata(api, "web_tools", "1.0.0", "Built-in web_fetch and web_search tools (Tavily/Brave/Exa/DDG)");

    PiExtHooks hooks = { 0 };
    hooks.on_session_start = web_on_session_start;
    api->register_hooks(api, &hooks);

    PiExtTool fetch_tool = {
        "web_fetch",
        "Fetch a web page or API endpoint over HTTP/HTTPS and return readable text (HTML tags stripped automatically unless raw=true).",
        "{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\",\"description\":\"http:// or https:// URL\"},\"max_chars\":{\"type\":\"integer\",\"description\":\"Maximum returned characters (256..100000, default 20000)\"},\"raw\":{\"type\":\"boolean\",\"description\":\"Return raw response body without HTML stripping\"}},\"required\":[\"url\"]}",
        web_fetch_execute,
        NULL,
        true
    };
    api->register_tool(api, &fetch_tool);

    PiExtTool search_tool = {
        "web_search",
        "Search the web using Tavily, Brave, Exa (when API keys are set), PI_WEB_SEARCH_URL, or keyless DuckDuckGo fallback.",
        "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\",\"description\":\"Search query\"},\"count\":{\"type\":\"integer\",\"description\":\"Number of results (1..10, default 5)\"},\"provider\":{\"type\":\"string\",\"enum\":[\"auto\",\"tavily\",\"brave\",\"exa\",\"ddg\"],\"description\":\"Search backend (default auto)\"}},\"required\":[\"query\"]}",
        web_search_execute,
        NULL,
        true
    };
    api->register_tool(api, &search_tool);

    PiExtCommand cmd = { "fetch", "Fetch a URL and print readable text (/fetch <url>)", fetch_cmd, NULL };
    api->register_command(api, &cmd);
}
