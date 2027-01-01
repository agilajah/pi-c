#include "settings.h"
#include "json.h"
#include "provider.h"
#include "str.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static char *g_agent_dir_override = NULL;
static char *g_session_dir_override = NULL;
static bool g_offline_override = false;
static int g_active_budgets[6] = {0, 0, 0, 0, 0, 0};
static bool g_active_hw_cursor = false;
static bool g_active_clear_shrink = false;

void pi_settings_set_agent_dir(const char *dir) {
    free(g_agent_dir_override);
    g_agent_dir_override = (dir && dir[0]) ? pi_strdup(dir) : NULL;
}

char *pi_settings_agent_dir(void) {
    if (g_agent_dir_override && g_agent_dir_override[0]) return pi_strdup(g_agent_dir_override);
    const char *env = getenv("PI_CODING_AGENT_DIR");
    if (env && env[0]) return pi_strdup(env);
    char *home = pi_home_dir();
    char *p = pi_path_join(home, ".pi/agent");
    free(home);
    return p;
}

void pi_settings_set_session_dir(const char *dir) {
    free(g_session_dir_override);
    g_session_dir_override = (dir && dir[0]) ? pi_strdup(dir) : NULL;
}

char *pi_settings_session_dir(void) {
    if (g_session_dir_override && g_session_dir_override[0]) return pi_strdup(g_session_dir_override);
    const char *env = getenv("PI_CODING_AGENT_SESSION_DIR");
    if (env && env[0]) return pi_strdup(env);
    return NULL;
}

void pi_settings_set_offline(bool offline) {
    g_offline_override = offline;
}

bool pi_settings_is_offline(void) {
    if (g_offline_override) return true;
    const char *env = getenv("PI_OFFLINE");
    if (env && (strcmp(env, "1") == 0 || pi_strcasecmp(env, "true") == 0 || pi_strcasecmp(env, "yes") == 0)) {
        return true;
    }
    return false;
}

static char *settings_path(void) {
    char *home = pi_home_dir();
    char *p = pi_path_join(home, ".pi/c-settings.json");
    free(home);
    return p;
}

static char *primary_auth_path(void) {
    char *adir = pi_settings_agent_dir();
    char *p = pi_path_join(adir, "auth.json");
    free(adir);
    return p;
}

static char *legacy_auth_path(void) {
    char *home = pi_home_dir();
    char *p = pi_path_join(home, ".pi/auth.json");
    free(home);
    return p;
}

int64_t pi_epoch_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
    }
    return (int64_t)time(NULL) * 1000;
}

void pi_settings_defaults(PiSettings *st) {
    memset(st, 0, sizeof(*st));
    snprintf(st->default_thinking, sizeof(st->default_thinking), "off");
    snprintf(st->theme, sizeof(st->theme), "dark");
    st->expand_tools = false;
    st->show_thinking = true;
}

static void apply_upstream_settings_json(PiSettings *st, JsonVal *root) {
    if (!st || !root || root->type != JSON_OBJ) return;
    const char *th = json_get_str(root, "theme", NULL);
    if (th && th[0]) snprintf(st->theme, sizeof(st->theme), "%s", th);
    const char *off = json_get_str(root, "offload", NULL);
    if (off && off[0]) snprintf(st->offload, sizeof(st->offload), "%s", off);
    const char *dt = json_get_str(root, "default_thinking", NULL);
    if (!dt) dt = json_get_str(root, "defaultThinkingLevel", NULL);
    if (dt && dt[0]) snprintf(st->default_thinking, sizeof(st->default_thinking), "%s", dt);

    if (json_obj_get(root, "showHardwareCursor")) {
        st->show_hardware_cursor = json_get_bool(root, "showHardwareCursor", st->show_hardware_cursor);
    }
    JsonVal *term = json_obj_get(root, "terminal");
    if (term && term->type == JSON_OBJ && json_obj_get(term, "clearOnShrink")) {
        st->clear_on_shrink = json_get_bool(term, "clearOnShrink", st->clear_on_shrink);
    }
    if (json_obj_get(root, "clearOnShrink")) {
        st->clear_on_shrink = json_get_bool(root, "clearOnShrink", st->clear_on_shrink);
    }
    JsonVal *tb = json_obj_get(root, "thinkingBudgets");
    if (tb && tb->type == JSON_OBJ) {
        static const char *const kNames[6] = { "off", "minimal", "low", "medium", "high", "xhigh" };
        for (int i = 1; i < 6; i++) {
            JsonVal *v = json_obj_get(tb, kNames[i]);
            if (v && v->type == JSON_NUM && v->num_val > 0) {
                st->thinking_budgets[i] = (int)v->num_val;
            }
        }
    }
}

static char *trusted_projects_path(void) {
    char *adir = pi_settings_agent_dir();
    char *p = pi_path_join(adir, "trusted-projects.json");
    free(adir);
    return p;
}

static char *canon_dir_path(const char *cwd) {
    if (!cwd || !cwd[0]) return NULL;
    char buf[4096];
    if (realpath(cwd, buf)) return pi_strdup(buf);
    return pi_strdup(cwd);
}

bool pi_settings_is_project_trusted(const char *cwd) {
    char *canon = canon_dir_path(cwd);
    if (!canon) return false;
    char *tp = trusted_projects_path();
    char *raw = pi_read_file(tp, NULL);
    free(tp);
    if (!raw) { free(canon); return false; }
    char err[128];
    JsonVal *root = json_parse(raw, err, sizeof(err));
    free(raw);
    if (!root) { free(canon); return false; }
    JsonVal *arr = json_obj_get(root, "trusted");
    bool trusted = false;
    if (arr && arr->type == JSON_ARR) {
        size_t n = json_arr_len(arr);
        for (size_t i = 0; i < n; i++) {
            JsonVal *it = json_arr_get(arr, i);
            if (it && it->type == JSON_STR && it->str_val && strcmp(it->str_val, canon) == 0) {
                trusted = true;
                break;
            }
        }
    }
    json_free(root);
    free(canon);
    return trusted;
}

bool pi_settings_set_project_trusted(const char *cwd, bool trusted) {
    char *canon = canon_dir_path(cwd);
    if (!canon) return false;
    char *tp = trusted_projects_path();
    char *raw = pi_read_file(tp, NULL);
    JsonVal *root = NULL;
    if (raw) {
        char err[128];
        root = json_parse(raw, err, sizeof(err));
        free(raw);
    }
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"trusted\":[");
    bool first = true;
    bool already = false;
    if (root) {
        JsonVal *arr = json_obj_get(root, "trusted");
        if (arr && arr->type == JSON_ARR) {
            size_t n = json_arr_len(arr);
            for (size_t i = 0; i < n; i++) {
                JsonVal *it = json_arr_get(arr, i);
                if (!it || it->type != JSON_STR || !it->str_val) continue;
                if (strcmp(it->str_val, canon) == 0) {
                    already = true;
                    if (!trusted) continue;
                }
                if (!first) sb_putc(&sb, ',');
                first = false;
                json_write_escaped(&sb, it->str_val);
            }
        }
        json_free(root);
    }
    if (trusted && !already) {
        if (!first) sb_putc(&sb, ',');
        json_write_escaped(&sb, canon);
    }
    sb_puts(&sb, "]}\n");
    bool ok = pi_write_file_atomic(tp, sb.data, sb.len, 0600);
    sb_free(&sb);
    free(tp);
    free(canon);
    return ok;
}

void pi_settings_set_active_budgets(const int budgets[6]) {
    for (int i = 0; i < 6; i++) g_active_budgets[i] = budgets ? budgets[i] : 0;
}

int pi_settings_thinking_budget(int level) {
    if (level < 0 || level >= 6) return 0;
    return g_active_budgets[level];
}

static bool env_is_truthy(const char *name) {
    const char *v = getenv(name);
    return v && (strcmp(v, "1") == 0 || pi_strcasecmp(v, "true") == 0 || pi_strcasecmp(v, "yes") == 0);
}

bool pi_settings_show_hardware_cursor(void) {
    if (env_is_truthy("PI_HARDWARE_CURSOR")) return true;
    return g_active_hw_cursor;
}

bool pi_settings_clear_on_shrink(void) {
    if (env_is_truthy("PI_CLEAR_ON_SHRINK")) return true;
    return g_active_clear_shrink;
}

bool pi_settings_load(PiSettings *st) {
    pi_settings_defaults(st);
    bool loaded_any = false;

    /* 1) Upstream global ~/.pi/agent/settings.json */
    char *adir = pi_settings_agent_dir();
    char *upath = pi_path_join(adir, "settings.json");
    free(adir);
    char *uraw = pi_read_file(upath, NULL);
    free(upath);
    if (uraw) {
        char uerr[128];
        JsonVal *uroot = json_parse(uraw, uerr, sizeof(uerr));
        free(uraw);
        if (uroot) {
            apply_upstream_settings_json(st, uroot);
            json_free(uroot);
            loaded_any = true;
        }
    }

    /* 2) pi-c UI prefs (~/.pi/c-settings.json) */
    char *path = settings_path();
    char *raw = pi_read_file(path, NULL);
    free(path);
    if (raw) {
        char err[128];
        JsonVal *root = json_parse(raw, err, sizeof(err));
        free(raw);
        if (root) {
            const char *dp = json_get_str(root, "default_provider", "");
            const char *dm = json_get_str(root, "default_model", "");
            const char *dt = json_get_str(root, "default_thinking", "");
            const char *th = json_get_str(root, "theme", "");
            const char *off = json_get_str(root, "offload", "");
            if (dp[0]) snprintf(st->default_provider, sizeof(st->default_provider), "%s", dp);
            if (dm[0]) snprintf(st->default_model, sizeof(st->default_model), "%s", dm);
            if (dt[0]) snprintf(st->default_thinking, sizeof(st->default_thinking), "%s", dt);
            if (th[0]) snprintf(st->theme, sizeof(st->theme), "%s", th);
            if (off[0]) snprintf(st->offload, sizeof(st->offload), "%s", off);
            st->expand_tools = json_get_bool(root, "expand_tools", false);
            st->show_thinking = json_get_bool(root, "show_thinking", true);
            apply_upstream_settings_json(st, root);
            json_free(root);
            loaded_any = true;
        }
    }

    pi_settings_set_active_budgets(st->thinking_budgets);
    g_active_hw_cursor = st->show_hardware_cursor;
    g_active_clear_shrink = st->clear_on_shrink;
    return loaded_any;
}

void pi_settings_load_for_cwd(PiSettings *st, const char *cwd, bool force_trust, bool force_untrust) {
    (void)pi_settings_load(st);
    bool trusted = !force_untrust && (force_trust || (cwd && cwd[0] && pi_settings_is_project_trusted(cwd)));
    if (trusted && cwd && cwd[0]) {
        char *pp = pi_path_join(cwd, ".pi/settings.json");
        char *raw = pi_read_file(pp, NULL);
        free(pp);
        if (raw) {
            char err[128];
            JsonVal *root = json_parse(raw, err, sizeof(err));
            free(raw);
            if (root) {
                apply_upstream_settings_json(st, root);
                json_free(root);
            }
        }
    }
    pi_settings_set_active_budgets(st->thinking_budgets);
    g_active_hw_cursor = st->show_hardware_cursor;
    g_active_clear_shrink = st->clear_on_shrink;
}

bool pi_settings_save(const PiSettings *st) {
    if (!st) return false;
    char *path = settings_path();
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\n  \"default_provider\": ");
    json_write_escaped(&sb, st->default_provider);
    sb_puts(&sb, ",\n  \"default_model\": ");
    json_write_escaped(&sb, st->default_model);
    sb_puts(&sb, ",\n  \"default_thinking\": ");
    json_write_escaped(&sb, st->default_thinking[0] ? st->default_thinking : "off");
    sb_puts(&sb, ",\n  \"theme\": ");
    json_write_escaped(&sb, st->theme[0] ? st->theme : "dark");
    sb_puts(&sb, ",\n  \"offload\": ");
    json_write_escaped(&sb, st->offload[0] ? st->offload : "none");
    sb_printf(&sb, ",\n  \"expand_tools\": %s", st->expand_tools ? "true" : "false");
    sb_printf(&sb, ",\n  \"show_thinking\": %s\n}\n", st->show_thinking ? "true" : "false");

    bool ok = pi_write_file_atomic(path, sb.data, sb.len, 0600);
    sb_free(&sb);
    free(path);
    return ok;
}

typedef struct AuthCacheSlot {
    char path[1024];
    time_t mtime;
    off_t size;
    bool valid;
    bool exists;
    JsonVal *root;
} AuthCacheSlot;

static AuthCacheSlot g_auth_cache[2];

static void auth_cache_invalidate(void) {
    for (int i = 0; i < 2; i++) {
        json_free(g_auth_cache[i].root);
        g_auth_cache[i].root = NULL;
        g_auth_cache[i].path[0] = '\0';
        g_auth_cache[i].valid = false;
        g_auth_cache[i].exists = false;
        g_auth_cache[i].mtime = 0;
        g_auth_cache[i].size = -1;
    }
}

void pi_auth_invalidate_cache(void) {
    auth_cache_invalidate();
}

static JsonVal *load_auth_file_cached(int slot, const char *path) {
    if (!path || slot < 0 || slot > 1) return NULL;
    AuthCacheSlot *c = &g_auth_cache[slot];
    struct stat st;
    bool exists = (stat(path, &st) == 0);
    if (c->valid && strcmp(c->path, path) == 0 && c->exists == exists &&
        (!exists || (c->mtime == st.st_mtime && c->size == st.st_size))) {
        return c->root;
    }
    json_free(c->root);
    c->root = NULL;
    snprintf(c->path, sizeof(c->path), "%s", path);
    c->exists = exists;
    c->mtime = exists ? st.st_mtime : 0;
    c->size = exists ? st.st_size : -1;
    c->valid = true;
    if (!exists) return NULL;
    char *raw = pi_read_file(path, NULL);
    if (!raw) return NULL;
    char err[128];
    JsonVal *root = json_parse(raw, err, sizeof(err));
    free(raw);
    if (root && root->type != JSON_OBJ) {
        json_free(root);
        return NULL;
    }
    c->root = root;
    return root;
}

static JsonVal *load_auth_file(const char *path) {
    if (!path) return NULL;
    char *raw = pi_read_file(path, NULL);
    if (!raw) return NULL;
    char err[128];
    JsonVal *root = json_parse(raw, err, sizeof(err));
    free(raw);
    if (root && root->type != JSON_OBJ) {
        json_free(root);
        return NULL;
    }
    return root;
}

static bool write_auth_object(const JsonVal *root, const char *skip_key, const char *set_key, const char *raw_entry_json) {
    char *path = primary_auth_path();
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "{\n");
    bool first = true;
    if (root && root->type == JSON_OBJ) {
        for (size_t i = 0; i < root->obj_len; i++) {
            const char *k = root->obj_pairs[i].key;
            if ((skip_key && strcmp(k, skip_key) == 0) || (set_key && strcmp(k, set_key) == 0)) {
                continue;
            }
            if (!first) sb_puts(&sb, ",\n");
            first = false;
            sb_puts(&sb, "  ");
            json_write_escaped(&sb, k);
            sb_puts(&sb, ": ");
            json_stringify(root->obj_pairs[i].val, &sb);
        }
    }
    if (set_key && raw_entry_json) {
        if (!first) sb_puts(&sb, ",\n");
        sb_puts(&sb, "  ");
        json_write_escaped(&sb, set_key);
        sb_puts(&sb, ": ");
        sb_puts(&sb, raw_entry_json);
    }
    sb_puts(&sb, "\n}\n");

    bool ok = pi_write_file_atomic(path, sb.data, sb.len, 0600);
    sb_free(&sb);
    free(path);
    return ok;
}

static char *resolve_bang_command(const char *cmd_str) {
    if (!cmd_str || !cmd_str[0]) return NULL;
    /* Simple in-process cache */
    static struct { char *cmd; char *val; } cache[16];
    static size_t cache_n = 0;
    for (size_t i = 0; i < cache_n; i++) {
        if (strcmp(cache[i].cmd, cmd_str) == 0) return pi_strdup(cache[i].val);
    }
    FILE *p = popen(cmd_str, "r");
    if (!p) return NULL;
    StrBuf sb;
    sb_init(&sb);
    char buf[512];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) sb_putn(&sb, buf, n);
    int st = pclose(p);
    if (st != 0) { sb_free(&sb); return NULL; }
    char *s = sb_take(&sb);
    size_t l = strlen(s);
    while (l > 0 && (s[l - 1] == '\n' || s[l - 1] == '\r')) s[--l] = '\0';
    if (!s[0]) { free(s); return NULL; }
    if (cache_n < 16) {
        cache[cache_n].cmd = pi_strdup(cmd_str);
        cache[cache_n].val = pi_strdup(s);
        cache_n++;
    }
    return s;
}

void pi_cred_free(PiCredential *c) {
    if (!c) return;
    free(c->token);
    free(c->refresh_token);
    free(c->account_id);
    free(c->enterprise_url);
    memset(c, 0, sizeof(*c));
}

static bool parse_cred_entry(const JsonVal *entry, PiCredential *out) {
    if (!entry || !out) return false;
    if (entry->type == JSON_STR && entry->str_val && entry->str_val[0]) {
        const char *k = entry->str_val;
        char *resolved = (k[0] == '!') ? resolve_bang_command(k + 1) : pi_strdup(k);
        if (!resolved || !resolved[0]) { free(resolved); return false; }
        out->type = PI_CRED_API_KEY;
        out->token = resolved;
        out->source = PI_AUTH_FILE;
        return true;
    }
    if (entry->type != JSON_OBJ) return false;

    const char *t = json_get_str(entry, "type", "");
    if (strcmp(t, "oauth") == 0) {
        const char *acc = json_get_str(entry, "access", NULL);
        const char *ref = json_get_str(entry, "refresh", NULL);
        if ((!acc || !acc[0]) && (!ref || !ref[0])) return false;
        out->type = PI_CRED_OAUTH;
        out->token = acc && acc[0] ? pi_strdup(acc) : NULL;
        out->refresh_token = ref && ref[0] ? pi_strdup(ref) : NULL;
        int64_t exp = (int64_t)json_get_num(entry, "expires", 0.0);
        if (exp > 0 && exp < 100000000000LL) exp *= 1000;
        out->expires_ms = exp;
        const char *aid = json_get_str(entry, "accountId", NULL);
        const char *eu = json_get_str(entry, "enterpriseUrl", NULL);
        if (aid && aid[0]) out->account_id = pi_strdup(aid);
        if (eu && eu[0]) out->enterprise_url = pi_strdup(eu);
        out->source = PI_AUTH_OAUTH;
        return true;
    }

    const char *key = json_get_str(entry, "key", NULL);
    if (!key) key = json_get_str(entry, "api_key", NULL);
    if (key && key[0]) {
        char *resolved = (key[0] == '!') ? resolve_bang_command(key + 1) : pi_strdup(key);
        if (!resolved || !resolved[0]) { free(resolved); return false; }
        out->type = PI_CRED_API_KEY;
        out->token = resolved;
        out->source = PI_AUTH_FILE;
        return true;
    }
    return false;
}

static const char *env_key_for_provider(const char *provider, bool *optional_out) {
    const char *alt = NULL;
    const char *env_name = pi_provider_env_var(provider, &alt, optional_out);
    if (!env_name) return NULL;
    const char *v = getenv(env_name);
    if ((!v || !v[0]) && alt) v = getenv(alt);
    if ((!v || !v[0]) && strcmp(provider, "anthropic") == 0) {
        v = getenv("ANTHROPIC_AUTH_TOKEN");
        if (!v || !v[0]) v = getenv("ANTHROPIC_OAUTH_TOKEN");
    }
    if ((!v || !v[0]) && strcmp(provider, "google-vertex") == 0) {
        v = getenv("GOOGLE_OAUTH_ACCESS_TOKEN");
    }
    if ((!v || !v[0]) && strcmp(provider, "cloudflare-ai-gateway") == 0) {
        v = getenv("CF_AIG_TOKEN");
    }
    return v;
}

bool pi_auth_get_credential(const char *provider, const char *override_key, PiCredential *out) {
    memset(out, 0, sizeof(*out));
    if (override_key && override_key[0]) {
        out->type = PI_CRED_API_KEY;
        out->token = pi_strdup(override_key);
        out->source = PI_AUTH_OVERRIDE;
        return true;
    }
    if (!provider || !provider[0]) return false;
    const char *canon = pi_provider_canonical_name(provider);
    bool diff = (canon && strcmp(canon, provider) != 0);

    /* 1. Primary ~/.pi/agent/auth.json (mtime+size cached) */
    char *p1 = primary_auth_path();
    JsonVal *r1 = load_auth_file_cached(0, p1);
    free(p1);
    if (r1) {
        JsonVal *e = json_obj_get(r1, provider);
        if (!e && diff) e = json_obj_get(r1, canon);
        if (parse_cred_entry(e, out)) return true;
    }

    /* 2. Legacy fallback ~/.pi/auth.json (mtime+size cached) */
    char *p2 = legacy_auth_path();
    JsonVal *r2 = load_auth_file_cached(1, p2);
    free(p2);
    if (r2) {
        JsonVal *e = json_obj_get(r2, provider);
        if (!e && diff) e = json_obj_get(r2, canon);
        if (parse_cred_entry(e, out)) return true;
    }

    /* 3. Environment variable */
    bool optional = false;
    const char *env = env_key_for_provider(canon ? canon : provider, &optional);
    if (env && env[0]) {
        out->type = PI_CRED_API_KEY;
        out->token = pi_strdup(env);
        out->source = PI_AUTH_ENV;
        return true;
    }

    /* 3b. Noosfera Vault ephemeral sandbox token (zero-secret BYOK proxy) */
    const char *vurl = getenv("NOOSFERA_VAULT_URL");
    const char *vtok = getenv("NOOSFERA_VAULT_TOKEN");
    if (vurl && vurl[0] && vtok && vtok[0] && pi_noosfera_vault_supports_provider(canon ? canon : provider)) {
        out->type = PI_CRED_API_KEY;
        out->token = pi_strdup(vtok);
        out->source = PI_AUTH_ENV;
        return true;
    }

    /* 4. Optional local providers (ollama, lmstudio) */
    if (optional) {
        out->type = PI_CRED_API_KEY;
        out->token = pi_strdup("local");
        out->source = PI_AUTH_ENV;
        return true;
    }
    return false;
}

bool pi_auth_set_key(const char *provider, const char *api_key) {
    if (!provider || !provider[0] || !api_key || !api_key[0]) return false;
    char *p = primary_auth_path();
    JsonVal *root = load_auth_file(p);
    free(p);

    StrBuf entry;
    sb_init(&entry);
    sb_puts(&entry, "{\"type\":\"api_key\",\"key\":");
    json_write_escaped(&entry, api_key);
    sb_putc(&entry, '}');
    bool ok = write_auth_object(root, NULL, provider, entry.data);
    auth_cache_invalidate();
    sb_free(&entry);
    json_free(root);
    return ok;
}

bool pi_auth_set_oauth(
    const char *provider,
    const char *access_token,
    const char *refresh_token,
    int64_t expires_ms,
    const char *account_id,
    const char *enterprise_url
) {
    if (!provider || !provider[0] || (!access_token && !refresh_token)) return false;
    char *p = primary_auth_path();
    JsonVal *root = load_auth_file(p);
    free(p);

    StrBuf entry;
    sb_init(&entry);
    sb_puts(&entry, "{\"type\":\"oauth\"");
    if (access_token && access_token[0]) {
        sb_puts(&entry, ",\"access\":");
        json_write_escaped(&entry, access_token);
    }
    if (refresh_token && refresh_token[0]) {
        sb_puts(&entry, ",\"refresh\":");
        json_write_escaped(&entry, refresh_token);
    }
    if (expires_ms > 0) {
        sb_printf(&entry, ",\"expires\":%lld", (long long)expires_ms);
    }
    if (account_id && account_id[0]) {
        sb_puts(&entry, ",\"accountId\":");
        json_write_escaped(&entry, account_id);
    }
    if (enterprise_url && enterprise_url[0]) {
        sb_puts(&entry, ",\"enterpriseUrl\":");
        json_write_escaped(&entry, enterprise_url);
    }
    sb_putc(&entry, '}');

    bool ok = write_auth_object(root, NULL, provider, entry.data);
    auth_cache_invalidate();
    sb_free(&entry);
    json_free(root);
    return ok;
}

bool pi_auth_remove_key(const char *provider) {
    if (!provider || !provider[0]) return false;
    char *p = primary_auth_path();
    JsonVal *root = load_auth_file(p);
    free(p);
    if (!root) return true;
    bool ok = write_auth_object(root, provider, NULL, NULL);
    auth_cache_invalidate();
    json_free(root);
    return ok;
}

PiAuthStatus pi_auth_status(const char *provider, const char *override_key) {
    PiCredential c;
    bool ok = pi_auth_get_credential(provider, override_key, &c);
    PiAuthStatus st = ok ? c.source : PI_AUTH_NONE;
    pi_cred_free(&c);
    return st;
}

const char *pi_auth_status_label(PiAuthStatus status) {
    switch (status) {
        case PI_AUTH_OVERRIDE: return "cli --api-key";
        case PI_AUTH_OAUTH:    return "oauth";
        case PI_AUTH_FILE:     return "api key";
        case PI_AUTH_ENV:      return "env";
        case PI_AUTH_NONE:     return "not configured";
    }
    return "not configured";
}
