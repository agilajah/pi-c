#include "oauth.h"
#include "http.h"
#include "json.h"
#include "settings.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const PiOAuthProviderInfo kOAuthProviders[] = {
    { "openai-codex",    "ChatGPT Plan (OpenAI Codex)", "Browser PKCE (localhost:1455)",      false },
    { "github-copilot",  "GitHub Copilot",              "Device code login",                  false },
    { "kimi-coding",     "Kimi Code Subscription",      "Device code login",                  false },
    { "anthropic",       "Claude Pro / Max (Anthropic)","Browser PKCE (paste code)",          true  },
};

const PiOAuthProviderInfo *pi_oauth_providers(size_t *out_count) {
    if (out_count) *out_count = sizeof(kOAuthProviders) / sizeof(kOAuthProviders[0]);
    return kOAuthProviders;
}

bool pi_oauth_supports_provider(const char *provider) {
    if (!provider) return false;
    size_t n = sizeof(kOAuthProviders) / sizeof(kOAuthProviders[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(kOAuthProviders[i].id, provider) == 0) return true;
    }
    return false;
}

/* ---------- Pure-C SHA-256 (FIPS 180-4) ---------- */
static const uint32_t kSha256K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

static uint32_t ror32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(uint32_t h[8], const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16) |
               ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b0 = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b0) ^ (a & c) ^ (b0 & c);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b0; b0 = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b0; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void pi_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    uint8_t blk[64];
    size_t i = 0;
    while (len - i >= 64) {
        sha256_block(h, data + i);
        i += 64;
    }
    size_t rem = len - i;
    memset(blk, 0, sizeof(blk));
    if (rem > 0) memcpy(blk, data + i, rem);
    blk[rem++] = 0x80;
    if (rem > 56) {
        sha256_block(h, blk);
        memset(blk, 0, sizeof(blk));
    }
    uint64_t bit_len = (uint64_t)len * 8;
    for (int k = 0; k < 8; k++) blk[63 - k] = (uint8_t)(bit_len >> (k * 8));
    sha256_block(h, blk);
    for (int k = 0; k < 8; k++) {
        out[k * 4]     = (uint8_t)(h[k] >> 24);
        out[k * 4 + 1] = (uint8_t)(h[k] >> 16);
        out[k * 4 + 2] = (uint8_t)(h[k] >> 8);
        out[k * 4 + 3] = (uint8_t)(h[k]);
    }
}

/* ---------- Base64URL ---------- */
static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

char *pi_base64url_encode(const uint8_t *data, size_t len) {
    StrBuf sb;
    sb_init(&sb);
    size_t i = 0;
    while (i < len) {
        uint32_t v = (uint32_t)data[i] << 16;
        if (i + 1 < len) v |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) v |= (uint32_t)data[i + 2];
        sb_putc(&sb, kB64[(v >> 18) & 63]);
        sb_putc(&sb, kB64[(v >> 12) & 63]);
        if (i + 1 < len) sb_putc(&sb, kB64[(v >> 6) & 63]);
        if (i + 2 < len) sb_putc(&sb, kB64[v & 63]);
        i += 3;
    }
    return sb_take(&sb);
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-' || c == '+') return 62;
    if (c == '_' || c == '/') return 63;
    return -1;
}

uint8_t *pi_base64url_decode(const char *s, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!s) return NULL;
    size_t slen = strlen(s);
    uint8_t *out = (uint8_t *)malloc(slen + 4);
    if (!out) return NULL;
    size_t n = 0;
    uint32_t buf = 0;
    int bits = 0;
    for (size_t i = 0; i < slen; i++) {
        if (s[i] == '=' || isspace((unsigned char)s[i])) continue;
        int v = b64_val((unsigned char)s[i]);
        if (v < 0) continue;
        buf = (buf << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[n++] = (uint8_t)((buf >> bits) & 0xFF);
        }
    }
    out[n] = '\0';
    if (out_len) *out_len = n;
    return out;
}

static bool rand_bytes(uint8_t *buf, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, buf + off, n - off);
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(fd);
    return off == n;
}

static void generate_pkce(char **verifier_out, char **challenge_out) {
    uint8_t raw[32];
    if (!rand_bytes(raw, sizeof(raw))) {
        for (size_t i = 0; i < sizeof(raw); i++) raw[i] = (uint8_t)(pi_now_ms() + i * 37);
    }
    *verifier_out = pi_base64url_encode(raw, sizeof(raw));
    uint8_t digest[32];
    pi_sha256((const uint8_t *)*verifier_out, strlen(*verifier_out), digest);
    *challenge_out = pi_base64url_encode(digest, 32);
}

static char *generate_state_hex(void) {
    uint8_t raw[16];
    if (!rand_bytes(raw, sizeof(raw))) {
        for (size_t i = 0; i < sizeof(raw); i++) raw[i] = (uint8_t)(pi_now_ms() ^ (i * 19));
    }
    char *s = (char *)malloc(33);
    if (!s) return pi_strdup("state0");
    for (int i = 0; i < 16; i++) snprintf(s + i * 2, 3, "%02x", raw[i]);
    s[32] = '\0';
    return s;
}

static void url_encode_append(StrBuf *sb, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == '~') sb_putc(sb, (char)*p);
        else sb_printf(sb, "%%%02X", (unsigned int)*p);
    }
}

static void open_browser(const char *url) {
    if (!url || !url[0]) return;
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        pid_t gpid = fork();
        if (gpid == 0) {
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
#ifdef __APPLE__
            char *argv[] = { (char *)"open", (char *)url, NULL };
            execvp("open", argv);
#else
            char *argv[] = { (char *)"xdg-open", (char *)url, NULL };
            execvp("xdg-open", argv);
#endif
            _exit(0);
        }
        _exit(0);
    }
    int st = 0;
    (void)waitpid(pid, &st, 0);
}

static void emit_status(const PiOAuthCallbacks *cbs, const char *msg) {
    if (cbs && cbs->on_status) cbs->on_status(msg, cbs->userdata);
}

static bool poll_sleep_ms(const PiOAuthCallbacks *cbs, int ms) {
    int waited = 0;
    while (waited < ms) {
        if (cbs && cbs->on_poll_tick && !cbs->on_poll_tick(cbs->userdata)) return false;
        int step = (ms - waited > 100) ? 100 : (ms - waited);
        struct pollfd p = { .fd = -1, .events = 0 };
        poll(&p, 0, step);
        waited += step;
    }
    return true;
}

/* ---------- Pure Parsing Helpers ---------- */
static char *extract_query_param(const char *query, const char *key) {
    size_t klen = strlen(key);
    const char *p = query;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *val = p + klen + 1;
            const char *end = val;
            while (*end && *end != '&' && *end != '#') end++;
            /* Simple percent decode */
            StrBuf sb;
            sb_init(&sb);
            for (const char *c = val; c < end; c++) {
                if (*c == '%' && c + 2 < end) {
                    char hx[3] = { c[1], c[2], 0 };
                    sb_putc(&sb, (char)strtol(hx, NULL, 16));
                    c += 2;
                } else if (*c == '+') {
                    sb_putc(&sb, ' ');
                } else {
                    sb_putc(&sb, *c);
                }
            }
            return sb_take(&sb);
        }
        const char *amp = strchr(p, '&');
        p = amp ? amp + 1 : NULL;
    }
    return NULL;
}

void pi_oauth_parse_callback_input(const char *input, char **code_out, char **state_out) {
    if (code_out) *code_out = NULL;
    if (state_out) *state_out = NULL;
    if (!input) return;
    char *copy = pi_strdup(input);
    char *s = pi_trim_inplace(copy);
    if (!s[0]) { free(copy); return; }

    const char *q = strchr(s, '?');
    if (q) {
        if (code_out) *code_out = extract_query_param(q + 1, "code");
        if (state_out) *state_out = extract_query_param(q + 1, "state");
        free(copy);
        return;
    }
    char *hash = strchr(s, '#');
    if (hash) {
        *hash = '\0';
        if (code_out) *code_out = pi_strdup(s);
        if (state_out) *state_out = pi_strdup(hash + 1);
        free(copy);
        return;
    }
    if (strstr(s, "code=")) {
        if (code_out) *code_out = extract_query_param(s, "code");
        if (state_out) *state_out = extract_query_param(s, "state");
        free(copy);
        return;
    }
    if (code_out) *code_out = pi_strdup(s);
    free(copy);
}

char *pi_oauth_extract_copilot_base_url(const char *token) {
    if (!token) return NULL;
    const char *p = strstr(token, "proxy-ep=");
    if (!p) return NULL;
    p += strlen("proxy-ep=");
    const char *end = strchr(p, ';');
    char *host = end ? pi_strndup(p, (size_t)(end - p)) : pi_strdup(p);
    if (!host || !host[0]) { free(host); return NULL; }
    StrBuf url;
    sb_init(&url);
    sb_puts(&url, "https://");
    if (pi_starts_with(host, "proxy.")) {
        sb_puts(&url, "api.");
        sb_puts(&url, host + 6);
    } else {
        sb_puts(&url, host);
    }
    free(host);
    return sb_take(&url);
}

char *pi_oauth_extract_jwt_account_id(const char *jwt) {
    if (!jwt) return NULL;
    const char *d1 = strchr(jwt, '.');
    if (!d1) return NULL;
    const char *d2 = strchr(d1 + 1, '.');
    if (!d2) return NULL;
    char *payload_b64 = pi_strndup(d1 + 1, (size_t)(d2 - (d1 + 1)));
    size_t plen = 0;
    uint8_t *decoded = pi_base64url_decode(payload_b64, &plen);
    free(payload_b64);
    if (!decoded) return NULL;
    char err[128];
    JsonVal *root = json_parse((const char *)decoded, err, sizeof(err));
    free(decoded);
    if (!root) return NULL;
    JsonVal *auth = json_obj_get(root, "https://api.openai.com/auth");
    const char *aid = json_get_str(auth, "chatgpt_account_id", NULL);
    char *res = (aid && aid[0]) ? pi_strdup(aid) : NULL;
    json_free(root);
    return res;
}

/* ---------- Localhost OAuth Callback Server ---------- */
static char *wait_localhost_callback(int port, const PiOAuthCallbacks *cbs, int timeout_sec) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return NULL;
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 1) != 0) {
        close(srv);
        return NULL;
    }

    int64_t deadline = pi_now_ms() + (int64_t)timeout_sec * 1000;
    char *code = NULL;
    while (pi_now_ms() < deadline) {
        if (cbs && cbs->on_poll_tick && !cbs->on_poll_tick(cbs->userdata)) break;
        struct pollfd pfd = { .fd = srv, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        int cfd = accept(srv, NULL, NULL);
        if (cfd < 0) continue;
        char req[4096];
        ssize_t n = read(cfd, req, sizeof(req) - 1);
        if (n > 0) {
            req[n] = '\0';
            char *sp1 = strchr(req, ' ');
            char *sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
            if (sp1 && sp2) {
                char *path = pi_strndup(sp1 + 1, (size_t)(sp2 - (sp1 + 1)));
                char *st = NULL;
                pi_oauth_parse_callback_input(path, &code, &st);
                free(st);
                free(path);
            }
            const char *html =
                "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n"
                "<html><body style='font-family:sans-serif;background:#111;color:#eee;padding:40px;text-align:center'>"
                "<h2>Signed in to pi-c</h2><p>You can close this browser tab and return to your terminal.</p></body></html>";
            ssize_t wr = write(cfd, html, strlen(html));
            (void)wr;
        }
        close(cfd);
        if (code && code[0]) break;
        free(code);
        code = NULL;
    }
    close(srv);
    return code;
}

/* ---------- Provider Flow: OpenAI Codex (ChatGPT Plan) ---------- */
static const char *kCodexClientId = "app_EMoamEEZ73f0CkXaXp7hrann";
static const char *kCodexTokenUrl = "https://auth.openai.com/oauth/token";
static const char *kCodexRedirect = "http://localhost:1455/auth/callback";

static bool login_openai_codex(const PiOAuthCallbacks *cbs, StrBuf *err_buf) {
    char *verifier = NULL, *challenge = NULL, *state = generate_state_hex();
    generate_pkce(&verifier, &challenge);

    StrBuf url;
    sb_init(&url);
    sb_puts(&url, "https://auth.openai.com/oauth/authorize?response_type=code&client_id=");
    url_encode_append(&url, kCodexClientId);
    sb_puts(&url, "&redirect_uri=");
    url_encode_append(&url, kCodexRedirect);
    sb_puts(&url, "&scope=");
    url_encode_append(&url, "openid profile email offline_access");
    sb_puts(&url, "&code_challenge=");
    url_encode_append(&url, challenge);
    sb_puts(&url, "&code_challenge_method=S256&state=");
    url_encode_append(&url, state);
    sb_puts(&url, "&id_token_add_organizations=true&codex_cli_simplified_flow=true");

    emit_status(cbs, "Opening browser for ChatGPT sign-in (waiting on localhost:1455)...");
    if (cbs && cbs->on_url) cbs->on_url(url.data, NULL, cbs->userdata);
    open_browser(url.data);
    sb_free(&url);
    free(challenge);
    free(state);

    char *code = wait_localhost_callback(1455, cbs, 180);
    if (!code && cbs && cbs->on_manual_input) {
        char buf[1024];
        if (cbs->on_manual_input("Paste redirect URL or code:", buf, sizeof(buf), cbs->userdata)) {
            char *st = NULL;
            pi_oauth_parse_callback_input(buf, &code, &st);
            free(st);
        }
    }
    if (!code || !code[0]) {
        free(code); free(verifier);
        if (err_buf) sb_puts(err_buf, "OpenAI Codex login cancelled or timed out");
        return false;
    }

    emit_status(cbs, "Exchanging authorization code for tokens...");
    StrBuf form; sb_init(&form);
    sb_puts(&form, "grant_type=authorization_code&client_id=");
    url_encode_append(&form, kCodexClientId);
    sb_puts(&form, "&code="); url_encode_append(&form, code);
    sb_puts(&form, "&code_verifier="); url_encode_append(&form, verifier);
    sb_puts(&form, "&redirect_uri="); url_encode_append(&form, kCodexRedirect);
    free(code); free(verifier);

    const char *hdrs[] = { "Content-Type: application/x-www-form-urlencoded", NULL };
    StrBuf resp; sb_init(&resp);
    int st = 0;
    bool ok = http_post_form(kCodexTokenUrl, hdrs, form.data, &resp, NULL, &st, err_buf);
    sb_free(&form);
    if (!ok) { sb_free(&resp); return false; }

    char jerr[128];
    JsonVal *root = json_parse(resp.data, jerr, sizeof(jerr));
    sb_free(&resp);
    const char *acc = json_get_str(root, "access_token", NULL);
    const char *ref = json_get_str(root, "refresh_token", NULL);
    int exp_sec = (int)json_get_num(root, "expires_in", 3600);
    if (!acc || !ref) {
        json_free(root);
        if (err_buf) sb_puts(err_buf, "OpenAI token response missing access_token/refresh_token");
        return false;
    }
    char *aid = pi_oauth_extract_jwt_account_id(acc);
    bool saved = pi_auth_set_oauth("openai-codex", acc, ref, pi_epoch_ms() + (int64_t)exp_sec * 1000, aid, NULL);
    free(aid);
    json_free(root);
    return saved;
}

/* ---------- Provider Flow: GitHub Copilot (Device Flow) ---------- */
static const char *kCopilotClientId = "Iv1.b507a08c87ecfe98";

static bool exchange_copilot_token(const char *gh_token, char **out_token, int64_t *out_exp_ms, StrBuf *err_buf) {
    StrBuf auth; sb_init(&auth);
    sb_printf(&auth, "Authorization: token %s", gh_token);
    const char *hdrs[] = {
        auth.data,
        "Accept: application/json",
        "User-Agent: GitHubCopilotChat/0.35.0",
        "Editor-Version: vscode/1.107.0",
        "Editor-Plugin-Version: copilot-chat/0.35.0",
        "Copilot-Integration-Id: vscode-chat",
        NULL
    };
    StrBuf resp; sb_init(&resp);
    int st = 0;
    bool ok = http_get_json("https://api.github.com/copilot_internal/v2/token", hdrs, &resp, NULL, &st, err_buf);
    sb_free(&auth);
    if (!ok) { sb_free(&resp); return false; }
    char jerr[128];
    JsonVal *root = json_parse(resp.data, jerr, sizeof(jerr));
    sb_free(&resp);
    const char *tok = json_get_str(root, "token", NULL);
    double exp_s = json_get_num(root, "expires_at", 0);
    if (!tok || !tok[0]) {
        json_free(root);
        if (err_buf) sb_puts(err_buf, "Copilot token exchange response missing token");
        return false;
    }
    *out_token = pi_strdup(tok);
    *out_exp_ms = exp_s > 0 ? (int64_t)(exp_s * 1000.0) : (pi_epoch_ms() + 1800 * 1000);
    json_free(root);
    return true;
}

static bool login_github_copilot(const PiOAuthCallbacks *cbs, StrBuf *err_buf) {
    const char *hdrs[] = { "Accept: application/json", "Content-Type: application/x-www-form-urlencoded", NULL };
    StrBuf form; sb_init(&form);
    sb_printf(&form, "client_id=%s&scope=read:user", kCopilotClientId);
    StrBuf resp; sb_init(&resp);
    int st = 0;
    bool ok = http_post_form("https://github.com/login/device/code", hdrs, form.data, &resp, NULL, &st, err_buf);
    sb_free(&form);
    if (!ok) { sb_free(&resp); return false; }

    char jerr[128];
    JsonVal *root = json_parse(resp.data, jerr, sizeof(jerr));
    sb_free(&resp);
    char *dc = pi_strdup(json_get_str(root, "device_code", ""));
    char *uc = pi_strdup(json_get_str(root, "user_code", ""));
    char *vu = pi_strdup(json_get_str(root, "verification_uri", "https://github.com/login/device"));
    int interval = (int)json_get_num(root, "interval", 5);
    int expires_in = (int)json_get_num(root, "expires_in", 900);
    json_free(root);

    if (!dc[0] || !uc[0]) {
        free(dc); free(uc); free(vu);
        if (err_buf) sb_puts(err_buf, "GitHub device code response missing fields");
        return false;
    }

    emit_status(cbs, "Enter the code on GitHub to authorize Copilot:");
    if (cbs && cbs->on_url) cbs->on_url(vu, uc, cbs->userdata);
    open_browser(vu);

    int64_t deadline = pi_now_ms() + (int64_t)expires_in * 1000;
    char *gh_token = NULL;
    while (pi_now_ms() < deadline) {
        if (!poll_sleep_ms(cbs, interval * 1000)) break;
        StrBuf pf; sb_init(&pf);
        sb_printf(&pf, "client_id=%s&device_code=%s&grant_type=urn:ietf:params:oauth:grant-type:device_code", kCopilotClientId, dc);
        StrBuf pr; sb_init(&pr);
        int pst = 0;
        StrBuf perr; sb_init(&perr);
        http_post_form("https://github.com/login/oauth/access_token", hdrs, pf.data, &pr, NULL, &pst, &perr);
        sb_free(&pf); sb_free(&perr);
        JsonVal *pj = json_parse(pr.data ? pr.data : "", jerr, sizeof(jerr));
        sb_free(&pr);
        if (pj) {
            const char *at = json_get_str(pj, "access_token", NULL);
            if (at && at[0]) {
                gh_token = pi_strdup(at);
                json_free(pj);
                break;
            }
            const char *er = json_get_str(pj, "error", "");
            if (strcmp(er, "slow_down") == 0) interval += 5;
            else if (er[0] && strcmp(er, "authorization_pending") != 0) {
                if (err_buf) sb_printf(err_buf, "GitHub OAuth error: %s", er);
                json_free(pj);
                break;
            }
            json_free(pj);
        }
    }
    free(dc); free(uc); free(vu);
    if (!gh_token) {
        if (err_buf && err_buf->len == 0) sb_puts(err_buf, "GitHub Copilot login cancelled or timed out");
        return false;
    }

    emit_status(cbs, "Exchanging GitHub token for Copilot session token...");
    char *copilot_tok = NULL;
    int64_t exp_ms = 0;
    bool ex_ok = exchange_copilot_token(gh_token, &copilot_tok, &exp_ms, err_buf);
    if (!ex_ok) { free(gh_token); return false; }

    bool saved = pi_auth_set_oauth("github-copilot", copilot_tok, gh_token, exp_ms, NULL, NULL);
    free(copilot_tok);
    free(gh_token);
    return saved;
}

/* ---------- Provider Flow: Kimi Code (RFC 8628 Device Flow) ---------- */
static const char *kKimiClientId = "17e5f671-d194-4dfb-9706-5516cb48c098";

static bool login_kimi_coding(const PiOAuthCallbacks *cbs, StrBuf *err_buf) {
    const char *hdrs[] = { "Accept: application/json", "Content-Type: application/x-www-form-urlencoded", NULL };
    StrBuf form; sb_init(&form);
    sb_printf(&form, "client_id=%s", kKimiClientId);
    StrBuf resp; sb_init(&resp);
    int st = 0;
    bool ok = http_post_form("https://auth.kimi.com/api/oauth/device_authorization", hdrs, form.data, &resp, NULL, &st, err_buf);
    sb_free(&form);
    if (!ok) { sb_free(&resp); return false; }

    char jerr[128];
    JsonVal *root = json_parse(resp.data, jerr, sizeof(jerr));
    sb_free(&resp);
    char *dc = pi_strdup(json_get_str(root, "device_code", ""));
    char *uc = pi_strdup(json_get_str(root, "user_code", ""));
    const char *vc = json_get_str(root, "verification_uri_complete", NULL);
    char *vu = pi_strdup(vc && vc[0] ? vc : json_get_str(root, "verification_uri", "https://auth.kimi.com"));
    int interval = (int)json_get_num(root, "interval", 5);
    int expires_in = (int)json_get_num(root, "expires_in", 900);
    json_free(root);

    if (!dc[0] || !uc[0]) {
        free(dc); free(uc); free(vu);
        if (err_buf) sb_puts(err_buf, "Kimi Code device auth response missing fields");
        return false;
    }

    emit_status(cbs, "Complete Kimi Code sign-in in your browser:");
    if (cbs && cbs->on_url) cbs->on_url(vu, uc, cbs->userdata);
    open_browser(vu);

    int64_t deadline = pi_now_ms() + (int64_t)expires_in * 1000;
    bool saved = false;
    while (pi_now_ms() < deadline) {
        if (!poll_sleep_ms(cbs, interval * 1000)) break;
        StrBuf pf; sb_init(&pf);
        sb_printf(&pf, "client_id=%s&device_code=%s&grant_type=urn:ietf:params:oauth:grant-type:device_code", kKimiClientId, dc);
        StrBuf pr; sb_init(&pr);
        int pst = 0;
        StrBuf perr; sb_init(&perr);
        http_post_form("https://auth.kimi.com/api/oauth/token", hdrs, pf.data, &pr, NULL, &pst, &perr);
        sb_free(&pf); sb_free(&perr);
        JsonVal *pj = json_parse(pr.data ? pr.data : "", jerr, sizeof(jerr));
        sb_free(&pr);
        if (pj) {
            const char *at = json_get_str(pj, "access_token", NULL);
            if (at && at[0]) {
                const char *rt = json_get_str(pj, "refresh_token", NULL);
                int exp_s = (int)json_get_num(pj, "expires_in", 3600);
                saved = pi_auth_set_oauth("kimi-coding", at, rt, pi_epoch_ms() + (int64_t)exp_s * 1000, NULL, NULL);
                json_free(pj);
                break;
            }
            const char *er = json_get_str(pj, "error", "");
            if (strcmp(er, "slow_down") == 0) interval += 5;
            else if (er[0] && strcmp(er, "authorization_pending") != 0) {
                if (err_buf) sb_printf(err_buf, "Kimi OAuth error: %s", er);
                json_free(pj);
                break;
            }
            json_free(pj);
        }
    }
    free(dc); free(uc); free(vu);
    if (!saved && err_buf && err_buf->len == 0) sb_puts(err_buf, "Kimi Code login cancelled or timed out");
    return saved;
}

/* ---------- Provider Flow: Anthropic (Claude Pro/Max PKCE) ---------- */
static const char *kAnthropicClientId = "9d1c250a-e61b-44d9-88ed-5944d1962f5e";
static const char *kAnthropicRedirect = "https://console.anthropic.com/oauth/code/callback";
static const char *kAnthropicTokenUrl = "https://console.anthropic.com/v1/oauth/token";

static bool login_anthropic_oauth(const PiOAuthCallbacks *cbs, StrBuf *err_buf) {
    char *verifier = NULL, *challenge = NULL;
    generate_pkce(&verifier, &challenge);

    StrBuf url; sb_init(&url);
    sb_puts(&url, "https://claude.ai/oauth/authorize?code=true&client_id=");
    url_encode_append(&url, kAnthropicClientId);
    sb_puts(&url, "&response_type=code&redirect_uri=");
    url_encode_append(&url, kAnthropicRedirect);
    sb_puts(&url, "&scope=");
    url_encode_append(&url, "org:create_api_key user:profile user:inference");
    sb_puts(&url, "&code_challenge="); url_encode_append(&url, challenge);
    sb_puts(&url, "&code_challenge_method=S256&state="); url_encode_append(&url, verifier);

    emit_status(cbs, "Sign in with Claude in your browser, then paste the code#state:");
    if (cbs && cbs->on_url) cbs->on_url(url.data, NULL, cbs->userdata);
    open_browser(url.data);
    sb_free(&url);
    free(challenge);

    char input[1024] = {0};
    if (!cbs || !cbs->on_manual_input ||
        !cbs->on_manual_input("Paste code#state from browser:", input, sizeof(input), cbs->userdata)) {
        free(verifier);
        if (err_buf) sb_puts(err_buf, "Anthropic login cancelled");
        return false;
    }

    char *code = NULL, *state = NULL;
    pi_oauth_parse_callback_input(input, &code, &state);
    if (!code || !code[0]) {
        free(code); free(state); free(verifier);
        if (err_buf) sb_puts(err_buf, "invalid authorization code");
        return false;
    }

    emit_status(cbs, "Exchanging code for Claude OAuth token...");
    StrBuf body; sb_init(&body);
    sb_puts(&body, "{\"grant_type\":\"authorization_code\",\"client_id\":");
    json_write_escaped(&body, kAnthropicClientId);
    sb_puts(&body, ",\"code\":"); json_write_escaped(&body, code);
    sb_puts(&body, ",\"state\":"); json_write_escaped(&body, state && state[0] ? state : verifier);
    sb_puts(&body, ",\"redirect_uri\":"); json_write_escaped(&body, kAnthropicRedirect);
    sb_puts(&body, ",\"code_verifier\":"); json_write_escaped(&body, verifier);
    sb_putc(&body, '}');
    free(code); free(state); free(verifier);

    const char *hdrs[] = { "Content-Type: application/json", NULL };
    StrBuf resp; sb_init(&resp);
    int st = 0;
    bool ok = http_post_json(kAnthropicTokenUrl, hdrs, body.data, &resp, NULL, &st, err_buf);
    sb_free(&body);
    if (!ok) { sb_free(&resp); return false; }

    char jerr[128];
    JsonVal *root = json_parse(resp.data, jerr, sizeof(jerr));
    sb_free(&resp);
    const char *acc = json_get_str(root, "access_token", NULL);
    const char *ref = json_get_str(root, "refresh_token", NULL);
    int exp_s = (int)json_get_num(root, "expires_in", 3600);
    if (!acc || !acc[0]) {
        json_free(root);
        if (err_buf) sb_puts(err_buf, "Anthropic OAuth response missing access_token");
        return false;
    }
    bool saved = pi_auth_set_oauth("anthropic", acc, ref, pi_epoch_ms() + (int64_t)exp_s * 1000, NULL, NULL);
    json_free(root);
    return saved;
}

bool pi_oauth_login(const char *provider, const PiOAuthCallbacks *cbs, StrBuf *err_buf) {
    if (!provider) return false;
    if (strcmp(provider, "openai-codex") == 0) return login_openai_codex(cbs, err_buf);
    if (strcmp(provider, "github-copilot") == 0) return login_github_copilot(cbs, err_buf);
    if (strcmp(provider, "kimi-coding") == 0) return login_kimi_coding(cbs, err_buf);
    if (strcmp(provider, "anthropic") == 0) return login_anthropic_oauth(cbs, err_buf);
    if (err_buf) sb_printf(err_buf, "OAuth login is not configured for '%s' — use API key login instead", provider);
    return false;
}

/* ---------- Auto-Refresh (Single-Flight Across Threads & Processes) ---------- */
#define PI_OAUTH_REFRESH_MARGIN_MS 120000LL

static pthread_mutex_t g_oauth_refresh_mu = PTHREAD_MUTEX_INITIALIZER;

static char *oauth_backoff_path(const char *provider) {
    char *adir = pi_settings_agent_dir();
    if (!adir || !adir[0] || !provider || !provider[0]) {
        free(adir);
        return NULL;
    }
    (void)pi_mkdir_p(adir);
    char fname[128];
    size_t j = 0;
    const char *prefix = "oauth_backoff_";
    size_t plen = strlen(prefix);
    memcpy(fname, prefix, plen);
    j = plen;
    for (size_t i = 0; provider[i] && j + 1 < sizeof(fname); i++) {
        unsigned char c = (unsigned char)provider[i];
        fname[j++] = (isalnum(c) || c == '-' || c == '_') ? (char)c : '_';
    }
    fname[j] = '\0';
    char *bpath = pi_path_join(adir, fname);
    free(adir);
    return bpath;
}

static int64_t oauth_get_backoff_until(const char *provider) {
    char *bpath = oauth_backoff_path(provider);
    if (!bpath) return 0;
    char *raw = pi_read_file(bpath, NULL);
    free(bpath);
    if (!raw) return 0;
    int64_t val = strtoll(raw, NULL, 10);
    free(raw);
    return val > 0 ? val : 0;
}

static void oauth_set_backoff_until(const char *provider, int64_t until_ms) {
    char *bpath = oauth_backoff_path(provider);
    if (!bpath) return;
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%lld\n", (long long)until_ms);
    if (n > 0) (void)pi_write_file_atomic(bpath, buf, (size_t)n, 0600);
    free(bpath);
}

static void oauth_clear_backoff(const char *provider) {
    char *bpath = oauth_backoff_path(provider);
    if (!bpath) return;
    (void)unlink(bpath);
    free(bpath);
}

static int64_t oauth_429_backoff_ms(void) {
    const char *env = getenv("PI_OAUTH_429_BACKOFF_MS");
    if (env && env[0]) {
        int64_t v = strtoll(env, NULL, 10);
        if (v > 0) {
            if (v < 100) v = 100;
            if (v > 600000) v = 600000;
            return v;
        }
    }
    return 60000LL;
}

static bool oauth_token_still_usable(const PiCredential *cred, int64_t now_ms) {
    if (!cred || !cred->token || !cred->token[0]) return false;
    return (cred->expires_ms <= 0 || now_ms < cred->expires_ms);
}

static int oauth_lock_file(void) {
    char *adir = pi_settings_agent_dir();
    if (!adir || !adir[0]) {
        free(adir);
        return -1;
    }
    (void)pi_mkdir_p(adir);
    char *lpath = pi_path_join(adir, "oauth_refresh.lock");
    free(adir);
    if (!lpath) return -1;
    int fd = open(lpath, O_CREAT | O_RDWR, 0600);
    free(lpath);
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

static void oauth_unlock_file(int fd) {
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

static bool oauth_try_reload_fresh_from_disk(const char *provider, PiCredential *cred) {
    /* Bypass mtime+size cache inside the cross-process lock so same-second writes are always seen. */
    pi_auth_invalidate_cache();
    PiCredential disk_cred;
    memset(&disk_cred, 0, sizeof(disk_cred));
    if (!pi_auth_get_credential(provider, NULL, &disk_cred)) {
        pi_cred_free(&disk_cred);
        return false;
    }
    if (disk_cred.type == PI_CRED_OAUTH && disk_cred.token && disk_cred.token[0] &&
        disk_cred.expires_ms > 0 && pi_epoch_ms() < disk_cred.expires_ms - PI_OAUTH_REFRESH_MARGIN_MS) {
        free(cred->token);
        cred->token = disk_cred.token;
        disk_cred.token = NULL;
        if (disk_cred.refresh_token && disk_cred.refresh_token[0]) {
            free(cred->refresh_token);
            cred->refresh_token = disk_cred.refresh_token;
            disk_cred.refresh_token = NULL;
        }
        cred->expires_ms = disk_cred.expires_ms;
        if (disk_cred.account_id) {
            free(cred->account_id);
            cred->account_id = disk_cred.account_id;
            disk_cred.account_id = NULL;
        }
        if (disk_cred.enterprise_url) {
            free(cred->enterprise_url);
            cred->enterprise_url = disk_cred.enterprise_url;
            disk_cred.enterprise_url = NULL;
        }
        pi_cred_free(&disk_cred);
        return true;
    }
    /* Adopt newer refresh_token from disk if another process rotated it. */
    if (disk_cred.type == PI_CRED_OAUTH && disk_cred.refresh_token && disk_cred.refresh_token[0] &&
        (!cred->refresh_token || strcmp(disk_cred.refresh_token, cred->refresh_token) != 0)) {
        free(cred->refresh_token);
        cred->refresh_token = disk_cred.refresh_token;
        disk_cred.refresh_token = NULL;
    }
    pi_cred_free(&disk_cred);
    return false;
}

bool pi_oauth_ensure_fresh(const char *provider, PiCredential *cred, StrBuf *err_buf) {
    if (!provider || !cred || cred->type != PI_CRED_OAUTH) return true;
    if (!cred->refresh_token || !cred->refresh_token[0]) return true;
    if (cred->expires_ms > 0 && pi_epoch_ms() < cred->expires_ms - PI_OAUTH_REFRESH_MARGIN_MS) return true;

    pthread_mutex_lock(&g_oauth_refresh_mu);
    int lfd = oauth_lock_file();

    /* Double-checked locking: another thread/process may already have refreshed! */
    if (oauth_try_reload_fresh_from_disk(provider, cred)) {
        oauth_unlock_file(lfd);
        pthread_mutex_unlock(&g_oauth_refresh_mu);
        return true;
    }

    int64_t now_ms = pi_epoch_ms();
    int64_t backoff_until = oauth_get_backoff_until(provider);
    if (backoff_until > now_ms) {
        if (oauth_token_still_usable(cred, now_ms)) {
            oauth_unlock_file(lfd);
            pthread_mutex_unlock(&g_oauth_refresh_mu);
            return true;
        }
        if (err_buf) {
            int64_t rem_s = (backoff_until - now_ms + 999) / 1000;
            sb_printf(err_buf,
                "OAuth refresh for '%s' is rate-limited (cooldown %llds remaining). Run 'pi-c auth status' or 'pi-c auth login %s'.",
                provider, (long long)rem_s, provider);
        }
        oauth_unlock_file(lfd);
        pthread_mutex_unlock(&g_oauth_refresh_mu);
        return false;
    }

    bool result = true;
    const char *override_url = getenv("PI_OAUTH_TOKEN_URL");

    if (strcmp(provider, "github-copilot") == 0) {
        char *tok = NULL;
        int64_t exp_ms = 0;
        if (!exchange_copilot_token(cred->refresh_token, &tok, &exp_ms, err_buf)) {
            result = false;
        } else {
            free(cred->token);
            cred->token = tok;
            cred->expires_ms = exp_ms;
            pi_auth_set_oauth("github-copilot", cred->token, cred->refresh_token, exp_ms, NULL, cred->enterprise_url);
            oauth_clear_backoff(provider);
        }
    } else if (strcmp(provider, "openai-codex") == 0 || strcmp(provider, "kimi-coding") == 0) {
        const char *url = (override_url && override_url[0]) ? override_url
                        : (strcmp(provider, "openai-codex") == 0) ? kCodexTokenUrl
                        : "https://auth.kimi.com/api/oauth/token";
        const char *cid = (strcmp(provider, "openai-codex") == 0) ? kCodexClientId : kKimiClientId;
        StrBuf form; sb_init(&form);
        sb_puts(&form, "grant_type=refresh_token&refresh_token=");
        url_encode_append(&form, cred->refresh_token);
        sb_puts(&form, "&client_id=");
        url_encode_append(&form, cid);
        const char *hdrs[] = { "Content-Type: application/x-www-form-urlencoded", NULL };
        StrBuf resp; sb_init(&resp);
        int st = 0;
        if (err_buf) sb_reset(err_buf);
        bool ok = http_post_form(url, hdrs, form.data, &resp, NULL, &st, err_buf);
        sb_free(&form);
        if (!ok) {
            if (st == 429) {
                oauth_set_backoff_until(provider, pi_epoch_ms() + oauth_429_backoff_ms());
                if (oauth_try_reload_fresh_from_disk(provider, cred)) {
                    oauth_clear_backoff(provider);
                    if (err_buf) sb_reset(err_buf);
                    result = true;
                } else if (oauth_token_still_usable(cred, pi_epoch_ms())) {
                    if (err_buf) sb_reset(err_buf);
                    result = true;
                } else {
                    if (err_buf) {
                        sb_reset(err_buf);
                        sb_printf(err_buf,
                            "OAuth token refresh failed for '%s' (HTTP 429: rate limited; cooldown active). Run 'pi-c auth status' or 'pi-c auth login %s'.",
                            provider, provider);
                    }
                    result = false;
                }
            } else {
                result = false;
            }
        } else if (cred->expires_ms <= 0 || pi_epoch_ms() >= cred->expires_ms - PI_OAUTH_REFRESH_MARGIN_MS) {
            char jerr[128];
            JsonVal *root = json_parse(resp.data, jerr, sizeof(jerr));
            const char *acc = json_get_str(root, "access_token", NULL);
            const char *ref = json_get_str(root, "refresh_token", cred->refresh_token);
            int exp_s = (int)json_get_num(root, "expires_in", 3600);
            if (!acc || !acc[0]) {
                result = false;
            } else {
                free(cred->token); cred->token = pi_strdup(acc);
                char *new_ref = pi_strdup(ref);
                free(cred->refresh_token); cred->refresh_token = new_ref;
                cred->expires_ms = pi_epoch_ms() + (int64_t)exp_s * 1000;
                if (strcmp(provider, "openai-codex") == 0 && !cred->account_id) {
                    cred->account_id = pi_oauth_extract_jwt_account_id(acc);
                }
                pi_auth_set_oauth(provider, cred->token, cred->refresh_token, cred->expires_ms, cred->account_id, NULL);
                oauth_clear_backoff(provider);
            }
            json_free(root);
        }
        sb_free(&resp);
    } else if (strcmp(provider, "anthropic") == 0) {
        const char *url = (override_url && override_url[0]) ? override_url : kAnthropicTokenUrl;
        StrBuf body; sb_init(&body);
        sb_puts(&body, "{\"grant_type\":\"refresh_token\",\"client_id\":");
        json_write_escaped(&body, kAnthropicClientId);
        sb_puts(&body, ",\"refresh_token\":");
        json_write_escaped(&body, cred->refresh_token);
        sb_putc(&body, '}');
        const char *hdrs[] = { "Content-Type: application/json", NULL };
        StrBuf resp; sb_init(&resp);
        int st = 0;
        if (err_buf) sb_reset(err_buf);
        bool ok = http_post_json(url, hdrs, body.data, &resp, NULL, &st, err_buf);
        sb_free(&body);
        if (!ok) {
            if (st == 429) {
                oauth_set_backoff_until(provider, pi_epoch_ms() + oauth_429_backoff_ms());
                if (oauth_try_reload_fresh_from_disk(provider, cred)) {
                    oauth_clear_backoff(provider);
                    if (err_buf) sb_reset(err_buf);
                    result = true;
                } else if (oauth_token_still_usable(cred, pi_epoch_ms())) {
                    if (err_buf) sb_reset(err_buf);
                    result = true;
                } else {
                    if (err_buf) {
                        sb_reset(err_buf);
                        sb_printf(err_buf,
                            "OAuth token refresh failed for '%s' (HTTP 429: rate limited; cooldown active). Run 'pi-c auth status' or 'pi-c auth login %s'.",
                            provider, provider);
                    }
                    result = false;
                }
            } else {
                result = false;
            }
        } else if (cred->expires_ms <= 0 || pi_epoch_ms() >= cred->expires_ms - PI_OAUTH_REFRESH_MARGIN_MS) {
            char jerr[128];
            JsonVal *root = json_parse(resp.data, jerr, sizeof(jerr));
            const char *acc = json_get_str(root, "access_token", NULL);
            const char *ref = json_get_str(root, "refresh_token", cred->refresh_token);
            int exp_s = (int)json_get_num(root, "expires_in", 3600);
            if (!acc || !acc[0]) {
                result = false;
            } else {
                free(cred->token); cred->token = pi_strdup(acc);
                char *new_ref = pi_strdup(ref);
                free(cred->refresh_token); cred->refresh_token = new_ref;
                cred->expires_ms = pi_epoch_ms() + (int64_t)exp_s * 1000;
                pi_auth_set_oauth("anthropic", cred->token, cred->refresh_token, cred->expires_ms, NULL, NULL);
                oauth_clear_backoff(provider);
            }
            json_free(root);
        }
        sb_free(&resp);
    }

    oauth_unlock_file(lfd);
    pthread_mutex_unlock(&g_oauth_refresh_mu);
    return result;
}
