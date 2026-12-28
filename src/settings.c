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

bool pi_settings_load(PiSettings *st) {
    pi_settings_defaults(st);
    char *path = settings_path();
    char *raw = pi_read_file(path, NULL);
    free(path);
    if (!raw) return false;
    char err[128];
    JsonVal *root = json_parse(raw, err, sizeof(err));
    free(raw);
    if (!root) return false;

    const char *dp = json_get_str(root, "default_provider", "");
    const char *dm = json_get_str(root, "default_model", "");
    const char *dt = json_get_str(root, "default_thinking", "off");
    const char *th = json_get_str(root, "theme", "dark");
    const char *gid = json_get_str(root, "google_ai_ultra_client_id", "");
    const char *gsec = json_get_str(root, "google_ai_ultra_client_secret", "");
    if (dp[0]) snprintf(st->default_provider, sizeof(st->default_provider), "%s", dp);
    if (dm[0]) snprintf(st->default_model, sizeof(st->default_model), "%s", dm);
    if (dt[0]) snprintf(st->default_thinking, sizeof(st->default_thinking), "%s", dt);
    if (th[0]) snprintf(st->theme, sizeof(st->theme), "%s", th);
    if (gid[0]) snprintf(st->google_ai_ultra_client_id, sizeof(st->google_ai_ultra_client_id), "%s", gid);
    if (gsec[0]) snprintf(st->google_ai_ultra_client_secret, sizeof(st->google_ai_ultra_client_secret), "%s", gsec);
    st->expand_tools = json_get_bool(root, "expand_tools", false);
    st->show_thinking = json_get_bool(root, "show_thinking", true);

    json_free(root);
    return true;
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
    if (st->google_ai_ultra_client_id[0]) {
        sb_puts(&sb, ",\n  \"google_ai_ultra_client_id\": ");
        json_write_escaped(&sb, st->google_ai_ultra_client_id);
    }
    if (st->google_ai_ultra_client_secret[0]) {
        sb_puts(&sb, ",\n  \"google_ai_ultra_client_secret\": ");
        json_write_escaped(&sb, st->google_ai_ultra_client_secret);
    }
    sb_printf(&sb, ",\n  \"expand_tools\": %s", st->expand_tools ? "true" : "false");
    sb_printf(&sb, ",\n  \"show_thinking\": %s\n}\n", st->show_thinking ? "true" : "false");

    bool ok = pi_write_file(path, sb.data, sb.len);
    if (ok) chmod(path, 0600);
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

    bool ok = pi_write_file(path, sb.data, sb.len);
    if (ok) chmod(path, 0600);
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
    free(c->dpop_x);
    free(c->dpop_y);
    free(c->dpop_d);
    free(c->dpop_nonce);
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
        out->expires_ms = (int64_t)json_get_num(entry, "expires", 0.0);
        const char *aid = json_get_str(entry, "accountId", NULL);
        const char *eu = json_get_str(entry, "enterpriseUrl", NULL);
        if (aid && aid[0]) out->account_id = pi_strdup(aid);
        if (eu && eu[0]) out->enterprise_url = pi_strdup(eu);
        JsonVal *dk = json_obj_get(entry, "dpopKey");
        if (dk && dk->type == JSON_OBJ) {
            const char *dx = json_get_str(dk, "x", NULL);
            const char *dy = json_get_str(dk, "y", NULL);
            const char *dd = json_get_str(dk, "d", NULL);
            if (dx && dx[0] && dy && dy[0] && dd && dd[0]) {
                out->dpop_x = pi_strdup(dx);
                out->dpop_y = pi_strdup(dy);
                out->dpop_d = pi_strdup(dd);
            }
        }
        const char *dn = json_get_str(entry, "dpopNonce", NULL);
        if (dn && dn[0]) out->dpop_nonce = pi_strdup(dn);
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

    /* 1. Primary ~/.pi/agent/auth.json (mtime+size cached) */
    char *p1 = primary_auth_path();
    JsonVal *r1 = load_auth_file_cached(0, p1);
    free(p1);
    if (r1) {
        JsonVal *e = json_obj_get(r1, provider);
        if (parse_cred_entry(e, out)) return true;
    }

    /* 2. Legacy fallback ~/.pi/auth.json (mtime+size cached) */
    char *p2 = legacy_auth_path();
    JsonVal *r2 = load_auth_file_cached(1, p2);
    free(p2);
    if (r2) {
        JsonVal *e = json_obj_get(r2, provider);
        if (parse_cred_entry(e, out)) return true;
    }

    /* 3. Environment variable */
    bool optional = false;
    const char *env = env_key_for_provider(provider, &optional);
    if (env && env[0]) {
        out->type = PI_CRED_API_KEY;
        out->token = pi_strdup(env);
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

bool pi_auth_set_oauth_dpop(
    const char *provider,
    const char *access_token,
    const char *refresh_token,
    int64_t expires_ms,
    const char *dpop_x,
    const char *dpop_y,
    const char *dpop_d,
    const char *dpop_nonce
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
    if (dpop_x && dpop_x[0] && dpop_y && dpop_y[0] && dpop_d && dpop_d[0]) {
        sb_puts(&entry, ",\"dpopKey\":{\"kty\":\"EC\",\"crv\":\"P-256\",\"x\":");
        json_write_escaped(&entry, dpop_x);
        sb_puts(&entry, ",\"y\":");
        json_write_escaped(&entry, dpop_y);
        sb_puts(&entry, ",\"d\":");
        json_write_escaped(&entry, dpop_d);
        sb_putc(&entry, '}');
    }
    if (dpop_nonce && dpop_nonce[0]) {
        sb_puts(&entry, ",\"dpopNonce\":");
        json_write_escaped(&entry, dpop_nonce);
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
