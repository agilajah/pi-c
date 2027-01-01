#include "provider.h"
#include "acp.h"
#include "http.h"
#include "json.h"
#include "oauth.h"
#include "settings.h"
#include "sigv4.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <strings.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

typedef struct ProviderMeta {
    const char *name;
    const char *env_var;
    const char *env_var_alt;
    PiWireFormat wire;
    const char *default_base_url;
    bool key_optional;
} ProviderMeta;

static const ProviderMeta kProviderMeta[] = {
    { "anthropic",                   "ANTHROPIC_API_KEY",            NULL,                       PI_WIRE_ANTHROPIC, "https://api.anthropic.com",                                                       false },
    { "openai",                      "OPENAI_API_KEY",               NULL,                       PI_WIRE_OPENAI,    "https://api.openai.com/v1",                                                       false },
    { "openai-codex",                "OPENAI_API_KEY",               NULL,                       PI_WIRE_OPENAI_RESPONSES, "https://chatgpt.com/backend-api",                                          false },
    { "github-copilot",              "COPILOT_GITHUB_TOKEN",         NULL,                       PI_WIRE_OPENAI,    "https://api.individual.githubcopilot.com",                                        false },
    { "kimi-coding",                 "KIMI_API_KEY",                 NULL,                       PI_WIRE_OPENAI,    "https://api.kimi.com/coding/v1",                                                  false },
    { "google",                      "GEMINI_API_KEY",               "GOOGLE_API_KEY",           PI_WIRE_GOOGLE,    "https://generativelanguage.googleapis.com",                                       false },
    { "agy-acp",                     NULL,                           NULL,                       PI_WIRE_ACP,       "acp://agy",                                                                       false },
    { "gemini-acp",                  NULL,                           NULL,                       PI_WIRE_ACP,       "acp://gemini",                                                                    false },
    { "google-vertex",               "GOOGLE_CLOUD_API_KEY",         "GOOGLE_VERTEX_ACCESS_TOKEN", PI_WIRE_GOOGLE,  "https://us-central1-aiplatform.googleapis.com",                                   false },
    { "azure-openai",                "AZURE_OPENAI_API_KEY",         NULL,                       PI_WIRE_OPENAI,    "https://your-resource.openai.azure.com",                                          false },
    { "cloudflare-ai-gateway",       "CLOUDFLARE_AI_GATEWAY_API_KEY","CLOUDFLARE_API_KEY",       PI_WIRE_OPENAI,    "https://gateway.ai.cloudflare.com/v1",                                            false },
    { "cloudflare-workers-ai",       "CLOUDFLARE_API_KEY",           NULL,                       PI_WIRE_OPENAI,    "https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1",     false },
    { "amazon-bedrock",              "AWS_BEARER_TOKEN_BEDROCK",     "AWS_ACCESS_KEY_ID",        PI_WIRE_BEDROCK,   "https://bedrock-runtime.us-east-1.amazonaws.com",                                 false },
    { "xai",                         "XAI_API_KEY",                  NULL,                       PI_WIRE_OPENAI,    "https://api.x.ai/v1",                                                             false },
    { "deepseek",                    "DEEPSEEK_API_KEY",             NULL,                       PI_WIRE_OPENAI,    "https://api.deepseek.com/v1",                                                     false },
    { "groq",                        "GROQ_API_KEY",                 NULL,                       PI_WIRE_OPENAI,    "https://api.groq.com/openai/v1",                                                  false },
    { "mistral",                     "MISTRAL_API_KEY",              NULL,                       PI_WIRE_OPENAI,    "https://api.mistral.ai/v1",                                                       false },
    { "cerebras",                    "CEREBRAS_API_KEY",             NULL,                       PI_WIRE_OPENAI,    "https://api.cerebras.ai/v1",                                                      false },
    { "moonshotai",                  "MOONSHOT_API_KEY",             NULL,                       PI_WIRE_OPENAI,    "https://api.moonshot.ai/v1",                                                      false },
    { "moonshotai-cn",               "MOONSHOT_API_KEY",             NULL,                       PI_WIRE_OPENAI,    "https://api.moonshot.cn/v1",                                                      false },
    { "zhipuai",                     "ZHIPU_API_KEY",                NULL,                       PI_WIRE_OPENAI,    "https://open.bigmodel.cn/api/paas/v4",                                            false },
    { "zai",                         "ZAI_API_KEY",                  NULL,                       PI_WIRE_OPENAI,    "https://api.z.ai/api/coding/paas/v4",                                             false },
    { "zai-coding-cn",               "ZAI_CODING_CN_API_KEY",        NULL,                       PI_WIRE_OPENAI,    "https://open.bigmodel.cn/api/coding/paas/v4",                                     false },
    { "alibaba",                     "DASHSCOPE_API_KEY",            NULL,                       PI_WIRE_OPENAI,    "https://dashscope-intl.aliyuncs.com/compatible-mode/v1",                          false },
    { "qwen-token-plan",             "QWEN_TOKEN_PLAN_TEAM_API_KEY", "QWEN_TOKEN_PLAN_API_KEY",  PI_WIRE_OPENAI,    "https://token-plan.maas.qwencloudapi.com/compatible-mode/v1",                     false },
    { "qwen-token-plan-cn",          "QWEN_TOKEN_PLAN_TEAM_CN_API_KEY","QWEN_TOKEN_PLAN_CN_API_KEY",PI_WIRE_OPENAI, "https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1",                     false },
    { "qwen-token-plan-individual",  "QWEN_TOKEN_PLAN_INDIVIDUAL_API_KEY","QWEN_TOKEN_PLAN_API_KEY",PI_WIRE_OPENAI, "https://token-plan.maas.qwencloudapi.com/compatible-mode/v1",                     false },
    { "qwen-token-plan-individual-cn","QWEN_TOKEN_PLAN_INDIVIDUAL_CN_API_KEY","QWEN_TOKEN_PLAN_CN_API_KEY",PI_WIRE_OPENAI,"https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1",               false },
    { "togetherai",                  "TOGETHER_API_KEY",             NULL,                       PI_WIRE_OPENAI,    "https://api.together.xyz/v1",                                                     false },
    { "fireworks-ai",                "FIREWORKS_API_KEY",            NULL,                       PI_WIRE_OPENAI,    "https://api.fireworks.ai/inference/v1",                                           false },
    { "openrouter",                  "OPENROUTER_API_KEY",           NULL,                       PI_WIRE_OPENAI,    "https://openrouter.ai/api/v1",                                                    false },
    { "opencode",                    "OPENCODE_API_KEY",             NULL,                       PI_WIRE_OPENAI,    "https://opencode.ai/inference/openai/v1",                                         false },
    { "opencode-go",                 "OPENCODE_API_KEY",             NULL,                       PI_WIRE_OPENAI,    "https://opencode.ai/inference/go/openai/v1",                                      false },
    { "nvidia",                      "NVIDIA_API_KEY",               NULL,                       PI_WIRE_OPENAI,    "https://integrate.api.nvidia.com/v1",                                             false },
    { "huggingface",                 "HF_TOKEN",                     NULL,                       PI_WIRE_OPENAI,    "https://router.huggingface.co/v1",                                                false },
    { "minimax",                     "MINIMAX_API_KEY",              NULL,                       PI_WIRE_ANTHROPIC, "https://api.minimax.io/anthropic",                                                false },
    { "minimax-cn",                  "MINIMAX_CN_API_KEY",           NULL,                       PI_WIRE_ANTHROPIC, "https://api.minimaxi.com/anthropic",                                              false },
    { "baseten",                     "BASETEN_API_KEY",              NULL,                       PI_WIRE_OPENAI,    "https://inference.baseten.co/v1",                                                 false },
    { "vercel-ai-gateway",           "AI_GATEWAY_API_KEY",           NULL,                       PI_WIRE_ANTHROPIC, "https://ai-gateway.vercel.sh",                                                    false },
    { "xiaomi",                      "XIAOMI_API_KEY",               NULL,                       PI_WIRE_OPENAI,    "https://api.xiaomimimo.com/v1",                                                   false },
    { "xiaomi-token-plan-cn",        "XIAOMI_TOKEN_PLAN_CN_API_KEY", NULL,                       PI_WIRE_OPENAI,    "https://token-plan-cn.xiaomimimo.com/v1",                                         false },
    { "xiaomi-token-plan-ams",       "XIAOMI_TOKEN_PLAN_AMS_API_KEY",NULL,                       PI_WIRE_OPENAI,    "https://token-plan-ams.xiaomimimo.com/v1",                                        false },
    { "xiaomi-token-plan-sgp",       "XIAOMI_TOKEN_PLAN_SGP_API_KEY",NULL,                       PI_WIRE_OPENAI,    "https://token-plan-sgp.xiaomimimo.com/v1",                                        false },
    { "ant-ling",                    "ANT_LING_API_KEY",             NULL,                       PI_WIRE_OPENAI,    "https://api.ant-ling.com/v1",                                                     false },
    { "ollama",                      "OLLAMA_API_KEY",               NULL,                       PI_WIRE_OPENAI,    "http://127.0.0.1:11434/v1",                                                       true  },
    { "lmstudio",                    "LMSTUDIO_API_KEY",             NULL,                       PI_WIRE_OPENAI,    "http://127.0.0.1:1234/v1",                                                        true  },
    { "openai-compat",               "PI_API_KEY",                   "OPENAI_API_KEY",           PI_WIRE_OPENAI,    "http://127.0.0.1:8080/v1",                                                        false }
};

static const char *const kProviderNames[] = {
    "anthropic", "openai", "openai-codex", "github-copilot", "kimi-coding",
    "google", "agy-acp", "gemini-acp", "google-vertex", "azure-openai",
    "cloudflare-ai-gateway", "cloudflare-workers-ai", "amazon-bedrock",
    "xai", "deepseek", "groq", "mistral", "cerebras", "moonshotai",
    "moonshotai-cn", "zhipuai", "zai", "zai-coding-cn", "alibaba",
    "qwen-token-plan", "qwen-token-plan-cn", "qwen-token-plan-individual",
    "qwen-token-plan-individual-cn", "togetherai", "fireworks-ai",
    "openrouter", "opencode", "opencode-go", "nvidia", "huggingface",
    "minimax", "minimax-cn", "baseten", "vercel-ai-gateway", "xiaomi",
    "xiaomi-token-plan-cn", "xiaomi-token-plan-ams", "xiaomi-token-plan-sgp",
    "ant-ling", "ollama", "lmstudio", "openai-compat", NULL
};

const char *pi_provider_canonical_name(const char *provider) {
    if (!provider) return NULL;
    if (strcmp(provider, "gemini") == 0) return "google";
    if (strcmp(provider, "antigravity") == 0 || strcmp(provider, "agy") == 0) return "agy-acp";
    if (strcmp(provider, "gemini-cli") == 0) return "gemini-acp";
    if (strcmp(provider, "vertex") == 0) return "google-vertex";
    if (strcmp(provider, "azure") == 0) return "azure-openai";
    if (strcmp(provider, "together") == 0) return "togetherai";
    if (strcmp(provider, "fireworks") == 0 ||
        strcmp(provider, "fireworks_ai") == 0 ||
        strcmp(provider, "fireworks-nexus") == 0 ||
        strcmp(provider, "nexus") == 0) {
        return "fireworks-ai";
    }
    return provider;
}

static const ProviderMeta *find_provider_meta(const char *provider) {
    if (!provider) return NULL;
    provider = pi_provider_canonical_name(provider);
    size_t n = sizeof(kProviderMeta) / sizeof(kProviderMeta[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(kProviderMeta[i].name, provider) == 0) return &kProviderMeta[i];
    }
    return NULL;
}

const char *const *pi_provider_names(size_t *out_count) {
    if (out_count) *out_count = (sizeof(kProviderNames) / sizeof(kProviderNames[0])) - 1;
    return kProviderNames;
}

const char *pi_provider_env_var(const char *provider, const char **alt_out, bool *key_optional_out) {
    const ProviderMeta *pm = find_provider_meta(provider);
    if (!pm) {
        if (alt_out) *alt_out = NULL;
        if (key_optional_out) *key_optional_out = false;
        return NULL;
    }
    if (alt_out) *alt_out = pm->env_var_alt;
    if (key_optional_out) *key_optional_out = pm->key_optional;
    return pm->env_var;
}

static const PiModelInfo kModels[] = {
#include "models_catalog.inc"
};

static const PiModelInfo kAcpModels[] = {
    { "agy-acp",    "default",               "agy",          PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://agy" },
    { "agy-acp",    "gemini-4-neon",         "agy-neon",     PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://agy" },
    { "agy-acp",    "gemini-4-hydrogen",     "agy-hydrogen", PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://agy" },
    { "agy-acp",    "gemini-4-carbon",       "agy-carbon",   PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://agy" },
    { "agy-acp",    "gemini-helium",         "agy-helium",   PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://agy" },
    { "agy-acp",    "gemini-3.5-flash-lite", "agy-flash",    PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://agy" },
    { "gemini-acp", "default",               "gemini-acp",   PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://gemini" },
    { "gemini-acp", "gemini-2.5-pro",        NULL,           PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://gemini" },
    { "gemini-acp", "gemini-2.5-flash",      NULL,           PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://gemini" },
    { "gemini-acp", "gemini-3.5-flash-lite", NULL,           PI_WIRE_ACP, 1048576, 65536, true, 0.0, 0.0, "acp://gemini" },
};

static const PiModelInfo kUpstreamModels[] = {
#include "upstream_catalog.inc"
};

static PiWireFormat wire_for_provider(const char *provider);
static const char *default_url_for_provider(const char *provider);

#define PI_MAX_CUSTOM_PROVIDERS 32
#define PI_MAX_CUSTOM_HEADERS 16

typedef struct CustomProviderMeta {
    char name[64];
    char base_url[512];
    PiWireFormat wire;
    bool has_wire;
    char api_key_spec[256];
    char *headers[PI_MAX_CUSTOM_HEADERS];
    size_t header_count;
} CustomProviderMeta;

static CustomProviderMeta g_custom_providers[PI_MAX_CUSTOM_PROVIDERS];
static size_t g_custom_provider_count = 0;

static void clear_custom_providers(void) {
    for (size_t i = 0; i < g_custom_provider_count; i++) {
        for (size_t j = 0; j < g_custom_providers[i].header_count; j++) {
            free(g_custom_providers[i].headers[j]);
        }
        memset(&g_custom_providers[i], 0, sizeof(g_custom_providers[i]));
    }
    g_custom_provider_count = 0;
}

static const CustomProviderMeta *find_custom_provider(const char *provider) {
    if (!provider || !provider[0]) return NULL;
    for (size_t i = 0; i < g_custom_provider_count; i++) {
        if (strcmp(g_custom_providers[i].name, provider) == 0) return &g_custom_providers[i];
    }
    const char *canon = pi_provider_canonical_name(provider);
    if (canon && strcmp(canon, provider) != 0) {
        for (size_t i = 0; i < g_custom_provider_count; i++) {
            if (strcmp(g_custom_providers[i].name, canon) == 0) return &g_custom_providers[i];
        }
    }
    return NULL;
}

static bool parse_wire_name(const char *api, PiWireFormat *out) {
    if (!api || !api[0] || !out) return false;
    if (pi_strcasecmp(api, "anthropic-messages") == 0 || pi_strcasecmp(api, "anthropic") == 0) {
        *out = PI_WIRE_ANTHROPIC; return true;
    }
    if (pi_strcasecmp(api, "openai-responses") == 0 || pi_strcasecmp(api, "responses") == 0) {
        *out = PI_WIRE_OPENAI_RESPONSES; return true;
    }
    if (pi_strcasecmp(api, "openai-completions") == 0 || pi_strcasecmp(api, "openai") == 0 ||
        pi_strcasecmp(api, "openai-compat") == 0 || pi_strcasecmp(api, "chat-completions") == 0) {
        *out = PI_WIRE_OPENAI; return true;
    }
    if (pi_strcasecmp(api, "google-generative-ai") == 0 || pi_strcasecmp(api, "google") == 0 ||
        pi_strcasecmp(api, "gemini") == 0) {
        *out = PI_WIRE_GOOGLE; return true;
    }
    if (pi_strcasecmp(api, "bedrock-converse-stream") == 0 || pi_strcasecmp(api, "bedrock") == 0) {
        *out = PI_WIRE_BEDROCK; return true;
    }
    return false;
}

static char *sanitize_cfg_header_part(const char *s, bool forbid_colon) {
    StrBuf sb;
    sb_init(&sb);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '\r' || *p == '\n' || *p == '\0') continue;
        if (forbid_colon && *p == ':') continue;
        sb_putc(&sb, (char)*p);
    }
    return sb_take(&sb);
}

static bool looks_like_env_var_name(const char *s) {
    if (!s || !s[0]) return false;
    unsigned char c0 = (unsigned char)s[0];
    if (!(c0 >= 'A' && c0 <= 'Z')) return false;
    bool has_underscore = false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '_') { has_underscore = true; continue; }
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9'))) return false;
    }
    return has_underscore;
}

static char *resolve_custom_provider_api_key(const char *provider) {
    const CustomProviderMeta *cp = find_custom_provider(provider);
    if (!cp || !cp->api_key_spec[0]) return NULL;
    const char *spec = cp->api_key_spec;
    const char *ev = getenv(spec);
    if (ev && ev[0]) return pi_strdup(ev);
    if (looks_like_env_var_name(spec)) return NULL;
    return pi_strdup(spec);
}

static PiModelInfo *g_all_models = NULL;
static size_t g_all_model_count = 0;
static size_t g_all_model_cap = 0;

static char **g_custom_strs = NULL;
static size_t g_custom_str_count = 0;
static size_t g_custom_str_cap = 0;

static void push_all_model(const PiModelInfo *info) {
    if (!info || !info->provider || !info->id) return;
    for (size_t i = 0; i < g_all_model_count; i++) {
        if (strcmp(g_all_models[i].provider, info->provider) == 0 &&
            strcmp(g_all_models[i].id, info->id) == 0) {
            return;
        }
    }
    if (g_all_model_count == g_all_model_cap) {
        size_t ncap = g_all_model_cap ? g_all_model_cap * 2 : 1024;
        PiModelInfo *nm = (PiModelInfo *)realloc(g_all_models, ncap * sizeof(PiModelInfo));
        if (!nm) return;
        g_all_models = nm;
        g_all_model_cap = ncap;
    }
    g_all_models[g_all_model_count++] = *info;
}

static const char *intern_model_str(const char *s) {
    if (!s) return "";
    if (g_custom_str_count == g_custom_str_cap) {
        size_t ncap = g_custom_str_cap ? g_custom_str_cap * 2 : 256;
        char **ns = (char **)realloc(g_custom_strs, ncap * sizeof(char *));
        if (!ns) return "";
        g_custom_strs = ns;
        g_custom_str_cap = ncap;
    }
    g_custom_strs[g_custom_str_count] = pi_strdup(s);
    return g_custom_strs[g_custom_str_count++];
}

/* ---------- Google Vertex AI (gcloud ADC) ---------- */
static char *g_vertex_tok = NULL;
static int64_t g_vertex_tok_exp_ms = 0;

static bool vertex_is_exec_file(const char *path) {
    if (!path || !path[0]) return false;
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (S_ISDIR(st.st_mode)) return false;
    return access(path, X_OK) == 0;
}

static bool vertex_find_gcloud(char *out, size_t cap) {
    if (out && cap > 0) out[0] = '\0';
    const char *override = getenv("PI_GCLOUD_BIN");
    if (override && override[0]) {
        if (strchr(override, '/')) {
            if (vertex_is_exec_file(override)) {
                if (out && cap > 0) snprintf(out, cap, "%s", override);
                return true;
            }
            return false;
        }
        /* fall through to PATH search using override name */
    }
    const char *name = (override && override[0]) ? override : "gcloud";
    const char *path_env = getenv("PATH");
    if (!path_env || !path_env[0]) return false;
    const char *p = path_env;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        char cand[1024];
        if (len == 0) snprintf(cand, sizeof(cand), "./%s", name);
        else snprintf(cand, sizeof(cand), "%.*s/%s", (int)len, p, name);
        if (vertex_is_exec_file(cand)) {
            if (out && cap > 0) snprintf(out, cap, "%s", cand);
            return true;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

bool pi_vertex_gcloud_available(void) {
    return vertex_find_gcloud(NULL, 0);
}

static char *vertex_adc_path(void) {
    const char *env = getenv("GOOGLE_APPLICATION_CREDENTIALS");
    if (env && env[0]) return pi_strdup(env);
    char *home = pi_home_dir();
    char *p = pi_path_join(home, ".config/gcloud/application_default_credentials.json");
    free(home);
    return p;
}

bool pi_vertex_adc_available(void) {
    char *p = vertex_adc_path();
    bool ok = (p && access(p, R_OK) == 0);
    free(p);
    return ok;
}

static char *parse_gcloud_default_project(const char *path) {
    char *raw = pi_read_file(path, NULL);
    if (!raw) return NULL;
    char *result = NULL;
    bool in_core = false;
    char *p = raw;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *line = pi_trim_inplace(p);
        if (line[0] == '[') {
            in_core = (strcmp(line, "[core]") == 0);
        } else if (in_core && strncmp(line, "project", 7) == 0) {
            char *eq = strchr(line + 7, '=');
            if (eq) {
                char *key = pi_strndup(line, (size_t)(eq - line));
                char *tk = pi_trim_inplace(key);
                if (strcmp(tk, "project") == 0) {
                    char *val = pi_trim_inplace(eq + 1);
                    if (val[0]) {
                        free(result);
                        result = pi_strdup(val);
                    }
                }
                free(key);
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    free(raw);
    return result;
}

char *pi_vertex_resolve_project(void) {
    const char *ep = getenv("GOOGLE_CLOUD_PROJECT");
    if (!ep || !ep[0]) ep = getenv("GCLOUD_PROJECT");
    if (!ep || !ep[0]) ep = getenv("GCP_PROJECT");
    if (ep && ep[0]) return pi_strdup(ep);

    /* 2. Check ADC JSON (quota_project_id / project_id) */
    char *adc = vertex_adc_path();
    if (adc) {
        char *raw = pi_read_file(adc, NULL);
        free(adc);
        if (raw) {
            char err[128];
            JsonVal *root = json_parse(raw, err, sizeof(err));
            free(raw);
            if (root) {
                const char *qp = json_get_str(root, "quota_project_id", NULL);
                if (!qp || !qp[0]) qp = json_get_str(root, "project_id", NULL);
                if (qp && qp[0]) {
                    char *out = pi_strdup(qp);
                    json_free(root);
                    return out;
                }
                json_free(root);
            }
        }
    }

    /* 3. Check ~/.config/gcloud/configurations/config_default */
    char *home = pi_home_dir();
    char *cfg = pi_path_join(home, ".config/gcloud/configurations/config_default");
    free(home);
    char *proj = parse_gcloud_default_project(cfg);
    free(cfg);
    return proj;
}

void pi_vertex_clear_token_cache(void) {
    free(g_vertex_tok);
    g_vertex_tok = NULL;
    g_vertex_tok_exp_ms = 0;
}

char *pi_vertex_fetch_access_token(StrBuf *err_buf) {
    int64_t now = pi_now_ms();
    if (g_vertex_tok && g_vertex_tok[0] && now < g_vertex_tok_exp_ms) {
        return pi_strdup(g_vertex_tok);
    }

    char bin[1024];
    if (!vertex_find_gcloud(bin, sizeof(bin))) {
        if (err_buf) sb_puts(err_buf, "gcloud CLI not found in PATH — install Google Cloud SDK or set GOOGLE_VERTEX_ACCESS_TOKEN");
        return NULL;
    }

    int out_pipe[2] = { -1, -1 };
    int err_pipe[2] = { -1, -1 };
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        if (out_pipe[0] >= 0) { close(out_pipe[0]); close(out_pipe[1]); }
        if (err_pipe[0] >= 0) { close(err_pipe[0]); close(err_pipe[1]); }
        if (err_buf) sb_puts(err_buf, "pipe() failed while running gcloud");
        return NULL;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        if (err_buf) sb_puts(err_buf, "fork() failed while running gcloud");
        return NULL;
    }

    if (pid == 0) {
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(err_pipe[1], STDERR_FILENO);
        close(out_pipe[0]); close(out_pipe[1]);
        close(err_pipe[0]); close(err_pipe[1]);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        execl(bin, bin, "auth", "application-default", "print-access-token", (char *)NULL);
        _exit(127);
    }

    close(out_pipe[1]);
    close(err_pipe[1]);
    fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

    StrBuf out_sb; sb_init(&out_sb);
    StrBuf err_sb; sb_init(&err_sb);
    bool out_open = true, err_open = true;
    int64_t deadline = pi_now_ms() + 15000;
    char buf[2048];
    while ((out_open || err_open) && pi_now_ms() < deadline) {
        struct pollfd pfds[2];
        int nfds = 0, oi = -1, ei = -1;
        if (out_open) { oi = nfds; pfds[nfds].fd = out_pipe[0]; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        if (err_open) { ei = nfds; pfds[nfds].fd = err_pipe[0]; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0; nfds++; }
        int pr = poll(pfds, (nfds_t)nfds, 100);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (oi >= 0 && (pfds[oi].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n;
            while ((n = read(out_pipe[0], buf, sizeof(buf))) > 0) sb_putn(&out_sb, buf, (size_t)n);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) out_open = false;
        }
        if (ei >= 0 && (pfds[ei].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n;
            while ((n = read(err_pipe[0], buf, sizeof(buf))) > 0) sb_putn(&err_sb, buf, (size_t)n);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) err_open = false;
        }
    }
    close(out_pipe[0]);
    close(err_pipe[0]);
    int st = 0;
    if (waitpid(pid, &st, WNOHANG) == 0) {
        kill(pid, SIGTERM);
        waitpid(pid, &st, 0);
    }

    int rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    char *tok = out_sb.data ? pi_trim_inplace(out_sb.data) : (char *)"";
    if (rc != 0 || !tok[0]) {
        if (err_buf) {
            char *em = err_sb.data ? pi_trim_inplace(err_sb.data) : (char *)"";
            if (em[0]) sb_printf(err_buf, "%s", em);
            else sb_printf(err_buf, "gcloud print-access-token failed (exit %d)", rc);
        }
        sb_free(&out_sb);
        sb_free(&err_sb);
        return NULL;
    }

    char *res = pi_strdup(tok);
    free(g_vertex_tok);
    g_vertex_tok = pi_strdup(res);
    g_vertex_tok_exp_ms = pi_now_ms() + 2700000; /* 45 min cache */
    sb_free(&out_sb);
    sb_free(&err_sb);
    return res;
}

int pi_vertex_run_login(void) {
    char bin[1024];
    if (!vertex_find_gcloud(bin, sizeof(bin))) {
        fprintf(stderr, "error: gcloud CLI not found in PATH.\n"
                        "Install Google Cloud SDK and run: gcloud auth application-default login\n");
        return 1;
    }
    printf("Launching official Google Cloud ADC login (gcloud auth application-default login)...\n");
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "error: fork() failed\n");
        return 1;
    }
    if (pid == 0) {
        execl(bin, bin, "auth", "application-default", "login", (char *)NULL);
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    pi_vertex_clear_token_cache();
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

const PiModelInfo *pi_model_catalog(size_t *out_count) {
    if (out_count) *out_count = sizeof(kModels) / sizeof(kModels[0]);
    return kModels;
}

const PiModelInfo *pi_provider_list_all(size_t *out_count) {
    static char cached_path[1024] = {0};
    static time_t cached_mtime = 0;
    static off_t cached_size = -1;
    static bool cache_valid = false;

    char *adir = pi_settings_agent_dir();
    char *adir_models = pi_path_join(adir, "models.json");
    free(adir);
    char *home = pi_home_dir();
    char *home_models = pi_path_join(home, ".pi/models.json");
    free(home);
    char *cands[2] = { adir_models, home_models };
    char *found_path = NULL;
    struct stat st;
    memset(&st, 0, sizeof(st));
    bool found = false;
    for (int mp = 0; mp < 2; mp++) {
        if (stat(cands[mp], &st) == 0) {
            found_path = pi_strdup(cands[mp]);
            found = true;
            break;
        }
    }
    free(adir_models);
    free(home_models);

    if (cache_valid && g_all_models != NULL) {
        bool same = (!found && cached_path[0] == '\0') ||
                    (found && strcmp(cached_path, found_path) == 0 &&
                     st.st_mtime == cached_mtime && st.st_size == cached_size);
        if (same) {
            free(found_path);
            if (out_count) *out_count = g_all_model_count;
            return g_all_models;
        }
    }

    for (size_t i = 0; i < g_custom_str_count; i++) {
        free(g_custom_strs[i]);
        g_custom_strs[i] = NULL;
    }
    g_custom_str_count = 0;
    g_all_model_count = 0;
    clear_custom_providers();

    size_t built = sizeof(kModels) / sizeof(kModels[0]);
    for (size_t i = 0; i < built; i++) {
        push_all_model(&kModels[i]);
    }
    size_t an = sizeof(kAcpModels) / sizeof(kAcpModels[0]);
    for (size_t i = 0; i < an; i++) {
        push_all_model(&kAcpModels[i]);
    }
    size_t un = sizeof(kUpstreamModels) / sizeof(kUpstreamModels[0]);
    for (size_t i = 0; i < un; i++) {
        push_all_model(&kUpstreamModels[i]);
    }

    char *raw = found ? pi_read_file(found_path, NULL) : NULL;
    if (found) {
        snprintf(cached_path, sizeof(cached_path), "%s", found_path);
        cached_mtime = st.st_mtime;
        cached_size = st.st_size;
    } else {
        cached_path[0] = '\0';
        cached_mtime = 0;
        cached_size = -1;
    }
    cache_valid = true;
    free(found_path);
    if (raw) {
        char err[128];
        JsonVal *root = json_parse(raw, err, sizeof(err));
        free(raw);
        if (root) {
            JsonVal *provs = json_obj_get(root, "providers");
            if (provs && provs->type == JSON_OBJ) {
                for (size_t i = 0; i < provs->obj_len; i++) {
                    const char *pname = provs->obj_pairs[i].key;
                    JsonVal *pobj = provs->obj_pairs[i].val;
                    if (!pname || !pname[0] || !pobj || pobj->type != JSON_OBJ) continue;

                    const char *burl = json_get_str(pobj, "baseUrl", default_url_for_provider(pname));
                    const char *papi = json_get_str(pobj, "api", NULL);
                    const char *pakey = json_get_str(pobj, "apiKey", NULL);

                    PiWireFormat pwire = wire_for_provider(pname);
                    bool has_pwire = parse_wire_name(papi, &pwire);

                    if (g_custom_provider_count < PI_MAX_CUSTOM_PROVIDERS) {
                        CustomProviderMeta *cp = &g_custom_providers[g_custom_provider_count++];
                        memset(cp, 0, sizeof(*cp));
                        snprintf(cp->name, sizeof(cp->name), "%s", pname);
                        snprintf(cp->base_url, sizeof(cp->base_url), "%s", burl ? burl : "");
                        cp->wire = pwire;
                        cp->has_wire = has_pwire;
                        if (pakey && pakey[0]) {
                            snprintf(cp->api_key_spec, sizeof(cp->api_key_spec), "%s", pakey);
                        }
                        JsonVal *hdrs = json_obj_get(pobj, "headers");
                        if (hdrs && hdrs->type == JSON_OBJ) {
                            for (size_t hi = 0; hi < hdrs->obj_len && cp->header_count < PI_MAX_CUSTOM_HEADERS; hi++) {
                                const char *hk = hdrs->obj_pairs[hi].key;
                                JsonVal *hv = hdrs->obj_pairs[hi].val;
                                if (!hk || !hk[0] || !hv || hv->type != JSON_STR || !hv->str_val) continue;
                                char *sk = sanitize_cfg_header_part(hk, true);
                                char *sv = sanitize_cfg_header_part(hv->str_val, false);
                                if (sk[0]) {
                                    StrBuf hline; sb_init(&hline);
                                    sb_printf(&hline, "%s: %s", sk, sv);
                                    cp->headers[cp->header_count++] = sb_take(&hline);
                                }
                                free(sk);
                                free(sv);
                            }
                        }
                    }

                    JsonVal *mlist = json_obj_get(pobj, "models");
                    size_t mlen = json_arr_len(mlist);
                    for (size_t j = 0; j < mlen; j++) {
                        JsonVal *mj = json_arr_get(mlist, j);
                        const char *mid = json_get_str(mj, "id", NULL);
                        if (!mid || !mid[0]) continue;
                        const char *malias = json_get_str(mj, "alias", NULL);
                        if (!malias || !malias[0]) malias = json_get_str(mj, "name", NULL);
                        const char *mapi = json_get_str(mj, "api", NULL);
                        PiWireFormat mwire = pwire;
                        (void)parse_wire_name(mapi, &mwire);
                        JsonVal *cost = json_obj_get(mj, "cost");
                        double cin = cost ? json_get_num(cost, "input", 0.0) : 0.0;
                        double cout = cost ? json_get_num(cost, "output", 0.0) : 0.0;
                        PiModelInfo info;
                        memset(&info, 0, sizeof(info));
                        info.provider = intern_model_str(pname);
                        info.id = intern_model_str(mid);
                        info.alias = (malias && malias[0]) ? intern_model_str(malias) : NULL;
                        info.wire = mwire;
                        info.context_window = (int)json_get_num(mj, "contextWindow", 128000);
                        info.max_output = (int)json_get_num(mj, "maxTokens", 8192);
                        info.supports_thinking = json_get_bool(mj, "reasoning", false);
                        info.input_cost_per_m = cin;
                        info.output_cost_per_m = cout;
                        info.default_base_url = intern_model_str(burl);
                        push_all_model(&info);
                    }
                }
            }
            json_free(root);
        }
    }

    if (out_count) *out_count = g_all_model_count;
    return g_all_models;
}

bool pi_model_has_auth(const PiModelInfo *m, const char *override_key) {
    if (!m) return false;
    if (m->wire == PI_WIRE_ACP) return pi_acp_cli_available(m->provider, NULL, 0);
    if (strcmp(m->provider, "google-vertex") == 0 && pi_vertex_adc_available()) return true;
    char *k = pi_get_api_key(m->provider, override_key);
    bool ok = (k != NULL && k[0] != '\0');
    free(k);
    return ok;
}

const char *pi_role_name(PiRole role) {
    switch (role) {
        case PI_ROLE_USER: return "user";
        case PI_ROLE_ASSISTANT: return "assistant";
        case PI_ROLE_TOOL: return "tool";
    }
    return "user";
}

void pi_msg_init(PiMessage *m, PiRole role) {
    memset(m, 0, sizeof(*m));
    m->role = role;
    m->timestamp_ms = pi_now_ms();
}

void pi_msg_free(PiMessage *m) {
    if (!m) return;
    for (size_t i = 0; i < m->block_count; i++) {
        free(m->blocks[i].text);
        free(m->blocks[i].id);
        free(m->blocks[i].name);
        free(m->blocks[i].args_json);
        free(m->blocks[i].thought_sig);
        free(m->blocks[i].mime_type);
    }
    free(m->blocks);
    memset(m, 0, sizeof(*m));
}

static PiContentBlock *msg_push_block(PiMessage *m, PiBlockType t) {
    if (m->block_count == m->block_cap) {
        size_t ncap = m->block_cap ? m->block_cap * 2 : 4;
        PiContentBlock *nb = (PiContentBlock *)realloc(m->blocks, ncap * sizeof(PiContentBlock));
        if (!nb) return NULL;
        m->blocks = nb;
        m->block_cap = ncap;
    }
    PiContentBlock *b = &m->blocks[m->block_count++];
    memset(b, 0, sizeof(*b));
    b->type = t;
    return b;
}

void pi_msg_add_text(PiMessage *m, const char *text) {
    PiContentBlock *b = msg_push_block(m, PI_BLOCK_TEXT);
    if (b) b->text = pi_strdup(text ? text : "");
}

void pi_msg_add_thinking(PiMessage *m, const char *text) {
    PiContentBlock *b = msg_push_block(m, PI_BLOCK_THINKING);
    if (b) b->text = pi_strdup(text ? text : "");
}

void pi_msg_add_tool_call(PiMessage *m, const char *id, const char *name, const char *args_json) {
    PiContentBlock *b = msg_push_block(m, PI_BLOCK_TOOL_CALL);
    if (b) {
        b->id = pi_strdup(id ? id : "");
        b->name = pi_strdup(name ? name : "");
        b->args_json = pi_strdup(args_json && args_json[0] ? args_json : "{}");
    }
}

void pi_msg_add_tool_result(PiMessage *m, const char *tool_call_id, const char *name, const char *content, bool is_error) {
    PiContentBlock *b = msg_push_block(m, PI_BLOCK_TOOL_RESULT);
    if (b) {
        b->id = pi_strdup(tool_call_id ? tool_call_id : "");
        b->name = pi_strdup(name ? name : "");
        b->text = pi_strdup(content ? content : "");
        b->is_error = is_error;
    }
}

void pi_msg_add_image(PiMessage *m, const char *mime_type, const char *base64_data, const char *label) {
    PiContentBlock *b = msg_push_block(m, PI_BLOCK_IMAGE);
    if (b) {
        b->mime_type = pi_strdup(mime_type ? mime_type : "image/png");
        b->text = pi_strdup(base64_data ? base64_data : "");
        b->name = label ? pi_strdup(label) : NULL;
    }
}

const char *pi_thinking_name(PiThinkingLevel level) {
    switch (level) {
        case PI_THINK_OFF: return "off";
        case PI_THINK_MINIMAL: return "minimal";
        case PI_THINK_LOW: return "low";
        case PI_THINK_MEDIUM: return "medium";
        case PI_THINK_HIGH: return "high";
        case PI_THINK_XHIGH: return "xhigh";
    }
    return "off";
}

bool pi_parse_thinking(const char *s, PiThinkingLevel *out) {
    if (!s || !out) return false;
    if (pi_strcasecmp(s, "off") == 0 || pi_strcasecmp(s, "none") == 0) { *out = PI_THINK_OFF; return true; }
    if (pi_strcasecmp(s, "minimal") == 0 || pi_strcasecmp(s, "min") == 0) { *out = PI_THINK_MINIMAL; return true; }
    if (pi_strcasecmp(s, "low") == 0) { *out = PI_THINK_LOW; return true; }
    if (pi_strcasecmp(s, "medium") == 0 || pi_strcasecmp(s, "med") == 0) { *out = PI_THINK_MEDIUM; return true; }
    if (pi_strcasecmp(s, "high") == 0) { *out = PI_THINK_HIGH; return true; }
    if (pi_strcasecmp(s, "xhigh") == 0 || pi_strcasecmp(s, "max") == 0) { *out = PI_THINK_XHIGH; return true; }
    return false;
}

char *pi_get_api_key(const char *provider, const char *override_key) {
    PiCredential c;
    if (pi_auth_get_credential(provider, override_key, &c)) {
        char *tok = c.token ? pi_strdup(c.token) : NULL;
        pi_cred_free(&c);
        if (tok && tok[0]) return tok;
        free(tok);
    }
    return resolve_custom_provider_api_key(provider);
}

bool pi_noosfera_vault_supports_provider(const char *provider) {
    if (!provider || !provider[0]) return false;
    const char *canon = pi_provider_canonical_name(provider);
    if (!canon) canon = provider;
    return strcmp(canon, "anthropic") == 0 ||
           strcmp(canon, "openai") == 0 ||
           strcmp(canon, "fireworks-ai") == 0 ||
           strcmp(canon, "google") == 0 ||
           strcmp(canon, "google-vertex") == 0 ||
           strcmp(canon, "openrouter") == 0;
}

static bool noosfera_vault_active_for(const char *provider) {
    if (getenv("PI_BASE_URL") && getenv("PI_BASE_URL")[0]) return false;
    const char *vurl = getenv("NOOSFERA_VAULT_URL");
    const char *vtok = getenv("NOOSFERA_VAULT_TOKEN");
    if (!vurl || !vurl[0] || !vtok || !vtok[0]) return false;
    return pi_noosfera_vault_supports_provider(provider);
}

char *pi_get_base_url(const PiModelInfo *model) {
    const char *override = getenv("PI_BASE_URL");
    if (override && override[0]) {
        char *s = pi_strdup(override);
        size_t n = strlen(s);
        while (n > 1 && s[n - 1] == '/') s[--n] = '\0';
        return s;
    }
    if (model && noosfera_vault_active_for(model->provider)) {
        const char *vurl = getenv("NOOSFERA_VAULT_URL");
        const char *canon = pi_provider_canonical_name(model->provider);
        if (!canon) canon = model->provider;
        StrBuf sb;
        sb_init(&sb);
        sb_puts(&sb, vurl);
        while (sb.len > 1 && sb.data[sb.len - 1] == '/') {
            sb.data[--sb.len] = '\0';
        }
        sb_printf(&sb, "/%s", canon);
        return sb_take(&sb);
    }
    if (strcmp(model->provider, "ollama") == 0) {
        const char *host = getenv("OLLAMA_HOST");
        if (host && host[0]) {
            StrBuf sb;
            sb_init(&sb);
            if (!pi_starts_with(host, "http")) sb_puts(&sb, "http://");
            sb_puts(&sb, host);
            if (!pi_ends_with(host, "/v1")) sb_puts(&sb, "/v1");
            return sb_take(&sb);
        }
        PiCredential oc;
        bool has_real_key = pi_auth_get_credential("ollama", NULL, &oc) &&
                            oc.token && oc.token[0] && strcmp(oc.token, "local") != 0;
        pi_cred_free(&oc);
        if (has_real_key) {
            return pi_strdup("https://ollama.com/v1");
        }
        return pi_strdup("http://127.0.0.1:11434/v1");
    }
    if (strcmp(model->provider, "azure-openai") == 0) {
        const char *ep = getenv("AZURE_OPENAI_ENDPOINT");
        if (ep && ep[0]) {
            char *s = pi_strdup(ep);
            size_t n = strlen(s);
            while (n > 1 && s[n - 1] == '/') s[--n] = '\0';
            return s;
        }
    }
    if (strcmp(model->provider, "google-vertex") == 0) {
        const char *loc = getenv("GOOGLE_CLOUD_LOCATION");
        if (!loc || !loc[0]) loc = "us-central1";
        StrBuf sb; sb_init(&sb);
        if (strcmp(loc, "global") == 0) sb_puts(&sb, "https://aiplatform.googleapis.com");
        else sb_printf(&sb, "https://%s-aiplatform.googleapis.com", loc);
        return sb_take(&sb);
    }
    if (strcmp(model->provider, "cloudflare-ai-gateway") == 0 ||
        strcmp(model->provider, "cloudflare-workers-ai") == 0) {
        const char *acct = getenv("CLOUDFLARE_ACCOUNT_ID");
        const char *gw = getenv("CLOUDFLARE_GATEWAY_ID");
        if (model->default_base_url && strstr(model->default_base_url, "{CLOUDFLARE_")) {
            StrBuf sb; sb_init(&sb);
            const char *q = model->default_base_url;
            while (*q) {
                if (strncmp(q, "{CLOUDFLARE_ACCOUNT_ID}", 23) == 0) {
                    sb_puts(&sb, (acct && acct[0]) ? acct : "{CLOUDFLARE_ACCOUNT_ID}");
                    q += 23;
                } else if (strncmp(q, "{CLOUDFLARE_GATEWAY_ID}", 23) == 0) {
                    sb_puts(&sb, (gw && gw[0]) ? gw : "{CLOUDFLARE_GATEWAY_ID}");
                    q += 23;
                } else {
                    sb_putc(&sb, *q++);
                }
            }
            return sb_take(&sb);
        }
        if (strcmp(model->provider, "cloudflare-ai-gateway") == 0 && acct && acct[0] && gw && gw[0]) {
            StrBuf sb; sb_init(&sb);
            sb_printf(&sb, "https://gateway.ai.cloudflare.com/v1/%s/%s/compat", acct, gw);
            return sb_take(&sb);
        }
    }
    if (strcmp(model->provider, "amazon-bedrock") == 0) {
        const char *reg = getenv("AWS_REGION");
        if (!reg || !reg[0]) reg = getenv("AWS_DEFAULT_REGION");
        if (!reg || !reg[0]) reg = "us-east-1";
        StrBuf sb; sb_init(&sb);
        sb_printf(&sb, "https://bedrock-runtime.%s.amazonaws.com", reg);
        return sb_take(&sb);
    }
    return pi_strdup(model->default_base_url);
}

static void url_encode_path_seg(StrBuf *sb, const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' || *p == '~') {
            sb_putc(sb, (char)*p);
        } else {
            sb_putc(sb, '%');
            sb_putc(sb, hex[(*p >> 4) & 0x0f]);
            sb_putc(sb, hex[*p & 0x0f]);
        }
    }
}

void pi_provider_build_endpoint(const PiModelInfo *model, const char *base_url, StrBuf *url_out) {
    if (!model || !url_out) return;
    const char *base = (base_url && base_url[0]) ? base_url : model->default_base_url;
    if (strcmp(model->provider, "azure-openai") == 0) {
        const char *ver = getenv("AZURE_OPENAI_API_VERSION");
        if (!ver || !ver[0]) ver = "2024-10-21";
        sb_printf(url_out, "%s/openai/deployments/%s/chat/completions?api-version=%s", base, model->id, ver);
    } else if (strcmp(model->provider, "google-vertex") == 0) {
        if (noosfera_vault_active_for(model->provider)) {
            sb_printf(url_out, "%s/v1/publishers/google/models/%s:streamGenerateContent?alt=sse",
                base, model->id);
        } else {
            char *proj_owned = pi_vertex_resolve_project();
            const char *proj = (proj_owned && proj_owned[0]) ? proj_owned : "PROJECT_ID";
            const char *loc = getenv("GOOGLE_CLOUD_LOCATION");
            if (!loc || !loc[0]) loc = "us-central1";
            sb_printf(url_out, "%s/v1/projects/%s/locations/%s/publishers/google/models/%s:streamGenerateContent?alt=sse",
                base, proj, loc, model->id);
            free(proj_owned);
        }
    } else if (model->wire == PI_WIRE_BEDROCK) {
        sb_printf(url_out, "%s/model/", base);
        url_encode_path_seg(url_out, model->id);
        sb_puts(url_out, "/converse");
    } else if (model->wire == PI_WIRE_ANTHROPIC) {
        sb_printf(url_out, "%s/v1/messages", base);
    } else if (model->wire == PI_WIRE_GOOGLE) {
        if (pi_ends_with(base, "/v1beta") || pi_ends_with(base, "/v1")) {
            sb_printf(url_out, "%s/models/%s:streamGenerateContent?alt=sse", base, model->id);
        } else {
            sb_printf(url_out, "%s/v1beta/models/%s:streamGenerateContent?alt=sse", base, model->id);
        }
    } else if (model->wire == PI_WIRE_OPENAI_RESPONSES) {
        if (strstr(base, "chatgpt.com/backend-api") != NULL) {
            if (pi_ends_with(base, "/codex/responses")) sb_puts(url_out, base);
            else if (pi_ends_with(base, "/codex")) sb_printf(url_out, "%s/responses", base);
            else sb_printf(url_out, "%s/codex/responses", base);
        } else if (pi_ends_with(base, "/responses")) {
            sb_puts(url_out, base);
        } else {
            sb_printf(url_out, "%s/responses", base);
        }
    } else {
        sb_printf(url_out, "%s/chat/completions", base);
    }
}

static bool has_cred(const char *provider, const char *override_key) {
    if (pi_acp_is_provider(provider)) return pi_acp_cli_available(provider, NULL, 0);
    if (strcmp(provider, "google-vertex") == 0 && pi_vertex_adc_available()) return true;
    char *k = pi_get_api_key(provider, override_key);
    bool ok = (k != NULL && k[0] != '\0');
    free(k);
    return ok;
}

static bool starts_with_ci_local(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (!*s || tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) return false;
        s++;
        prefix++;
    }
    return true;
}

static bool is_openai_responses_model(const char *id) {
    if (!id || !id[0]) return false;
    return starts_with_ci_local(id, "gpt-5") ||
           starts_with_ci_local(id, "gpt-6") ||
           starts_with_ci_local(id, "gpt-daybreak") ||
           starts_with_ci_local(id, "o1") ||
           starts_with_ci_local(id, "o3") ||
           starts_with_ci_local(id, "o4") ||
           pi_icontains(id, "codex");
}

static PiWireFormat wire_for_provider(const char *provider) {
    const CustomProviderMeta *cp = find_custom_provider(provider);
    if (cp && cp->has_wire) return cp->wire;
    const ProviderMeta *pm = find_provider_meta(provider);
    return pm ? pm->wire : PI_WIRE_OPENAI;
}

static const char *default_url_for_provider(const char *provider) {
    const CustomProviderMeta *cp = find_custom_provider(provider);
    if (cp && cp->base_url[0]) return cp->base_url;
    const ProviderMeta *pm = find_provider_meta(provider);
    return pm ? pm->default_base_url : "https://api.openai.com/v1";
}

bool pi_provider_is_known(const char *provider) {
    if (!provider || !provider[0]) return false;
    (void)pi_provider_list_all(NULL);
    return find_provider_meta(provider) != NULL || find_custom_provider(provider) != NULL;
}

const PiModelInfo *pi_resolve_model(
    const char *provider_opt,
    const char *model_opt,
    const char *api_key_override,
    PiThinkingLevel *thinking_inout,
    PiModelInfo *custom_out,
    char *err_buf,
    size_t err_cap
) {
    size_t count = 0;
    const PiModelInfo *catalog = pi_provider_list_all(&count);
    char *prov = provider_opt ? pi_strdup(provider_opt) : NULL;
    char *mod = model_opt ? pi_strdup(model_opt) : NULL;
    bool requested_nexus = false;

    if (prov && (strcmp(prov, "nexus") == 0 || strcmp(prov, "fireworks-nexus") == 0)) {
        requested_nexus = true;
    }

    if (mod) {
        /* Handle optional :thinking suffix (unless ollama tag with digits/short name) */
        char *last_colon = strrchr(mod, ':');
        if (last_colon && last_colon != mod) {
            PiThinkingLevel tl;
            if (pi_parse_thinking(last_colon + 1, &tl)) {
                if (thinking_inout) *thinking_inout = tl;
                *last_colon = '\0';
            }
        }
        /* Handle provider/model prefix */
        if (!prov) {
            char *slash = strchr(mod, '/');
            if (slash && slash != mod) {
                char *maybe_prov = pi_strndup(mod, (size_t)(slash - mod));
                if (pi_provider_is_known(maybe_prov)) {
                    if (strcmp(maybe_prov, "nexus") == 0 || strcmp(maybe_prov, "fireworks-nexus") == 0) {
                        requested_nexus = true;
                    }
                    const char *canon = pi_provider_canonical_name(maybe_prov);
                    prov = pi_strdup(canon);
                    free(maybe_prov);
                    char *rest = pi_strdup(slash + 1);
                    free(mod);
                    mod = rest;
                } else {
                    free(maybe_prov);
                }
            }
        }
    }

    if (prov) {
        const char *canon = pi_provider_canonical_name(prov);
        if (canon && strcmp(canon, prov) != 0) {
            free(prov);
            prov = pi_strdup(canon);
        }
    }

    if (prov && strcmp(prov, "fireworks-ai") == 0) {
        if ((!mod || !mod[0]) && requested_nexus) {
            free(mod);
            mod = pi_strdup("accounts/fireworks/routers/auto");
        } else if (mod && (pi_strcasecmp(mod, "auto") == 0 || pi_strcasecmp(mod, "nexus") == 0)) {
            free(mod);
            mod = pi_strdup("accounts/fireworks/routers/auto");
        }
    }

    /* No model requested: pick first provider with credentials */
    if (!mod || !mod[0]) {
        const char *order[] = {
            "anthropic", "openai", "google", "openrouter", "xai", "deepseek",
            "groq", "mistral", "moonshotai", "zhipuai", "cerebras", "alibaba",
            "togetherai", "fireworks-ai", "agy-acp", "gemini-acp", NULL
        };
        for (int i = 0; order[i]; i++) {
            if (prov && strcmp(prov, order[i]) != 0) continue;
            if (has_cred(order[i], api_key_override)) {
                for (size_t j = 0; j < count; j++) {
                    if (strcmp(catalog[j].provider, order[i]) == 0) {
                        free(prov); free(mod);
                        return &catalog[j];
                    }
                }
            }
        }
        /* Default to first model in catalog (or matching provider) */
        for (size_t j = 0; j < count; j++) {
            if (!prov || strcmp(catalog[j].provider, prov) == 0) {
                free(prov); free(mod);
                return &catalog[j];
            }
        }
        free(prov); free(mod);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "unknown provider");
        return NULL;
    }

    /* Exact match on id or alias */
    for (size_t j = 0; j < count; j++) {
        if (prov && strcmp(catalog[j].provider, prov) != 0) continue;
        if (pi_strcasecmp(catalog[j].id, mod) == 0 ||
            (catalog[j].alias && pi_strcasecmp(catalog[j].alias, mod) == 0)) {
            free(prov); free(mod);
            return &catalog[j];
        }
    }

    /* Fuzzy substring match, prefer provider with credentials */
    const PiModelInfo *best = NULL;
    for (size_t j = 0; j < count; j++) {
        if (prov && strcmp(catalog[j].provider, prov) != 0) continue;
        if (pi_icontains(catalog[j].id, mod) ||
            (catalog[j].alias && pi_icontains(catalog[j].alias, mod))) {
            if (!best) best = &catalog[j];
            else if (has_cred(catalog[j].provider, api_key_override) && !has_cred(best->provider, api_key_override)) {
                best = &catalog[j];
            }
        }
    }
    if (best) {
        free(prov); free(mod);
        return best;
    }

    /* Reject unknown explicit provider unless PI_BASE_URL is configured */
    if (prov && !getenv("PI_BASE_URL") && !pi_provider_is_known(prov)) {
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "unknown provider '%s'", prov);
        free(prov); free(mod);
        return NULL;
    }

    /* Allow arbitrary custom model ID when provider is explicit or PI_BASE_URL is set */
    if ((prov || getenv("PI_BASE_URL")) && custom_out) {
        static char custom_prov[64];
        static char custom_id[256];
        const char *p = prov ? prov : "openai-compat";
        snprintf(custom_prov, sizeof(custom_prov), "%s", p);
        snprintf(custom_id, sizeof(custom_id), "%s", mod);
        memset(custom_out, 0, sizeof(*custom_out));
        custom_out->provider = custom_prov;
        custom_out->id = custom_id;
        custom_out->alias = NULL;
        custom_out->wire = wire_for_provider(p);
        custom_out->context_window = 128000;
        custom_out->max_output = 8192;
        custom_out->supports_thinking = false;
        if (strcmp(p, "openai") == 0 && is_openai_responses_model(mod)) {
            custom_out->wire = PI_WIRE_OPENAI_RESPONSES;
            custom_out->supports_thinking = true;
        }
        custom_out->default_base_url = default_url_for_provider(p);
        free(prov); free(mod);
        return custom_out;
    }

    if (err_buf && err_cap > 0) {
        snprintf(err_buf, err_cap, "unknown model '%s' (pass --provider or run --list-models)", mod);
    }
    free(prov); free(mod);
    return NULL;
}

static int thinking_budget(PiThinkingLevel level) {
    int custom = pi_settings_thinking_budget((int)level);
    if (custom > 0) return custom;
    switch (level) {
        case PI_THINK_MINIMAL: return 1024;
        case PI_THINK_LOW: return 2048;
        case PI_THINK_MEDIUM: return 8192;
        case PI_THINK_HIGH: return 16384;
        case PI_THINK_XHIGH: return 32768;
        default: return 0;
    }
}

/* ---------- Request JSON Serializers ---------- */

static bool is_valid_json_obj_str(const char *s) {
    if (!s || !s[0]) return false;
    char jerr[128];
    JsonVal *v = json_parse(s, jerr, sizeof(jerr));
    bool ok = (v && v->type == JSON_OBJ);
    json_free(v);
    return ok;
}

static void write_valid_json_obj(StrBuf *out, const char *s) {
    if (is_valid_json_obj_str(s)) {
        sb_puts(out, s);
    } else {
        sb_puts(out, "{}");
    }
}

static void build_anthropic_request(
    const PiModelInfo *model,
    const char *system_prompt,
    const PiMessage *messages,
    size_t msg_count,
    const PiToolDef *tools,
    size_t tool_count,
    PiThinkingLevel thinking,
    StrBuf *out
) {
    int max_tok = model->max_output > 0 ? model->max_output : 8192;
    int budget = (model->supports_thinking && thinking != PI_THINK_OFF) ? thinking_budget(thinking) : 0;
    if (budget > 0 && max_tok <= budget) max_tok = budget + 4096;

    sb_puts(out, "{\"model\":");
    json_write_escaped(out, model->id);
    sb_printf(out, ",\"max_tokens\":%d,\"stream\":true", max_tok);

    if (budget > 0) {
        const char *mid = model->id ? model->id : "";
        bool adaptive = (strstr(mid, "haiku-5") != NULL || strstr(mid, "sonnet-5") != NULL ||
                         strstr(mid, "opus-5") != NULL || strstr(mid, "-5-") != NULL ||
                         strstr(mid, "-5.") != NULL ||
                         strstr(mid, "-4-6") != NULL || strstr(mid, "-4.6") != NULL ||
                         strstr(mid, "-4-7") != NULL || strstr(mid, "-4.7") != NULL ||
                         strstr(mid, "-4-8") != NULL || strstr(mid, "-4.8") != NULL ||
                         pi_icontains(mid, "fable") || pi_icontains(mid, "mythos"));
        if (adaptive) {
            const char *effort = (thinking == PI_THINK_MINIMAL || thinking == PI_THINK_LOW) ? "low"
                               : (thinking == PI_THINK_MEDIUM) ? "medium"
                               : (thinking == PI_THINK_HIGH) ? "high" : "max";
            sb_printf(out, ",\"thinking\":{\"type\":\"adaptive\",\"display\":\"summarized\"},\"output_config\":{\"effort\":\"%s\"}", effort);
        } else {
            sb_printf(out, ",\"thinking\":{\"type\":\"enabled\",\"budget_tokens\":%d}", budget);
        }
    }
    if (system_prompt && system_prompt[0]) {
        sb_puts(out, ",\"system\":[{\"type\":\"text\",\"text\":");
        json_write_escaped(out, system_prompt);
        sb_puts(out, ",\"cache_control\":{\"type\":\"ephemeral\"}}]");
    }
    if (tool_count > 0) {
        sb_puts(out, ",\"tools\":[");
        for (size_t i = 0; i < tool_count; i++) {
            if (i > 0) sb_putc(out, ',');
            sb_puts(out, "{\"name\":");
            json_write_escaped(out, tools[i].name);
            sb_puts(out, ",\"description\":");
            json_write_escaped(out, tools[i].description);
            sb_puts(out, ",\"input_schema\":");
            sb_puts(out, tools[i].parameters_json_schema && tools[i].parameters_json_schema[0]
                    ? tools[i].parameters_json_schema : "{\"type\":\"object\",\"properties\":{}}");
            sb_putc(out, '}');
        }
        sb_putc(out, ']');
    }

    sb_puts(out, ",\"messages\":[");
    bool first_msg = true;
    for (size_t i = 0; i < msg_count; i++) {
        const PiMessage *m = &messages[i];
        if (!first_msg) sb_putc(out, ',');
        first_msg = false;
        const char *role = (m->role == PI_ROLE_ASSISTANT) ? "assistant" : "user";
        sb_puts(out, "{\"role\":\"");
        sb_puts(out, role);
        sb_puts(out, "\",\"content\":[");
        bool first_b = true;
        for (size_t j = 0; j < m->block_count; j++) {
            const PiContentBlock *b = &m->blocks[j];
            if (b->type == PI_BLOCK_THINKING) continue; /* omit unsigned thinking on replay */
            if (!first_b) sb_putc(out, ',');
            first_b = false;
            if (b->type == PI_BLOCK_TEXT) {
                sb_puts(out, "{\"type\":\"text\",\"text\":");
                json_write_escaped(out, b->text);
                sb_putc(out, '}');
            } else if (b->type == PI_BLOCK_TOOL_CALL) {
                sb_puts(out, "{\"type\":\"tool_use\",\"id\":");
                json_write_escaped(out, b->id);
                sb_puts(out, ",\"name\":");
                json_write_escaped(out, b->name);
                sb_puts(out, ",\"input\":");
                write_valid_json_obj(out, b->args_json);
                sb_putc(out, '}');
            } else if (b->type == PI_BLOCK_TOOL_RESULT) {
                sb_puts(out, "{\"type\":\"tool_result\",\"tool_use_id\":");
                json_write_escaped(out, b->id);
                sb_puts(out, ",\"content\":");
                json_write_escaped(out, b->text);
                if (b->is_error) sb_puts(out, ",\"is_error\":true");
                sb_putc(out, '}');
            } else if (b->type == PI_BLOCK_IMAGE) {
                sb_puts(out, "{\"type\":\"image\",\"source\":{\"type\":\"base64\",\"media_type\":");
                json_write_escaped(out, b->mime_type ? b->mime_type : "image/png");
                sb_puts(out, ",\"data\":");
                json_write_escaped(out, b->text ? b->text : "");
                sb_puts(out, "}}");
            }
        }
        if (first_b) {
            /* Prevent rejected empty content:[] on thinking-only messages. */
            sb_puts(out, "{\"type\":\"text\",\"text\":\" \"}");
        }
        sb_puts(out, "]}");
    }
    sb_puts(out, "]}");
}

static void build_openai_request(
    const PiModelInfo *model,
    const char *system_prompt,
    const PiMessage *messages,
    size_t msg_count,
    const PiToolDef *tools,
    size_t tool_count,
    PiThinkingLevel thinking,
    StrBuf *out
) {
    sb_puts(out, "{\"model\":");
    json_write_escaped(out, model->id);
    sb_puts(out, ",\"stream\":true");
    sb_puts(out, ",\"stream_options\":{\"include_usage\":true}");

    if (model->supports_thinking) {
        if (strcmp(model->provider, "fireworks-ai") == 0) {
            const char *effort = "none";
            if (thinking == PI_THINK_MINIMAL) effort = "minimal";
            else if (thinking == PI_THINK_LOW) effort = "low";
            else if (thinking == PI_THINK_MEDIUM) effort = "medium";
            else if (thinking == PI_THINK_HIGH || thinking == PI_THINK_XHIGH) effort = "high";
            sb_puts(out, ",\"reasoning_effort\":");
            json_write_escaped(out, effort);
        } else if (thinking != PI_THINK_OFF) {
            const char *effort = pi_thinking_name(thinking);
            if (thinking == PI_THINK_MINIMAL) effort = "low";
            else if (thinking == PI_THINK_XHIGH && strcmp(model->provider, "openai") != 0 && strcmp(model->provider, "openai-codex") != 0) effort = "high";
            sb_puts(out, ",\"reasoning_effort\":");
            json_write_escaped(out, effort);
        }
    }

    sb_puts(out, ",\"messages\":[");
    bool first = true;
    if (system_prompt && system_prompt[0]) {
        sb_puts(out, "{\"role\":\"system\",\"content\":");
        json_write_escaped(out, system_prompt);
        sb_putc(out, '}');
        first = false;
    }

    for (size_t i = 0; i < msg_count; i++) {
        const PiMessage *m = &messages[i];
        if (m->role == PI_ROLE_TOOL) {
            bool has_imgs = false;
            for (size_t j = 0; j < m->block_count; j++) {
                const PiContentBlock *b = &m->blocks[j];
                if (b->type == PI_BLOCK_IMAGE && b->text && b->text[0]) {
                    has_imgs = true;
                    continue;
                }
                if (b->type != PI_BLOCK_TOOL_RESULT) continue;
                if (!first) sb_putc(out, ',');
                first = false;
                sb_puts(out, "{\"role\":\"tool\",\"tool_call_id\":");
                json_write_escaped(out, b->id);
                sb_puts(out, ",\"content\":");
                json_write_escaped(out, b->text);
                sb_putc(out, '}');
            }
            if (has_imgs) {
                if (!first) sb_putc(out, ',');
                first = false;
                sb_puts(out, "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"[Image(s) returned by tool]\"}");
                for (size_t j = 0; j < m->block_count; j++) {
                    const PiContentBlock *b = &m->blocks[j];
                    if (b->type != PI_BLOCK_IMAGE || !b->text || !b->text[0]) continue;
                    sb_puts(out, ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:");
                    sb_puts(out, (b->mime_type && b->mime_type[0]) ? b->mime_type : "image/png");
                    sb_puts(out, ";base64,");
                    sb_puts(out, b->text);
                    sb_puts(out, "\"}}");
                }
                sb_puts(out, "]}");
            }
            continue;
        }
        if (!first) sb_putc(out, ',');
        first = false;
        sb_puts(out, "{\"role\":\"");
        sb_puts(out, m->role == PI_ROLE_ASSISTANT ? "assistant" : "user");
        sb_puts(out, "\",\"content\":");

        StrBuf text;
        sb_init(&text);
        bool has_text = false;
        bool has_tools = false;
        bool has_images = false;
        for (size_t j = 0; j < m->block_count; j++) {
            if (m->blocks[j].type == PI_BLOCK_TEXT) {
                if (has_text) sb_putc(&text, '\n');
                sb_puts(&text, m->blocks[j].text);
                has_text = true;
            } else if (m->blocks[j].type == PI_BLOCK_TOOL_CALL) {
                has_tools = true;
            } else if (m->blocks[j].type == PI_BLOCK_IMAGE) {
                has_images = true;
            }
        }
        if (has_images && m->role == PI_ROLE_USER) {
            sb_putc(out, '[');
            bool first_part = true;
            if (has_text) {
                sb_puts(out, "{\"type\":\"text\",\"text\":");
                json_write_escaped(out, text.data ? text.data : "");
                sb_putc(out, '}');
                first_part = false;
            }
            for (size_t j = 0; j < m->block_count; j++) {
                const PiContentBlock *b = &m->blocks[j];
                if (b->type != PI_BLOCK_IMAGE) continue;
                if (!first_part) sb_putc(out, ',');
                first_part = false;
                sb_puts(out, "{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:");
                sb_puts(out, b->mime_type ? b->mime_type : "image/png");
                sb_puts(out, ";base64,");
                sb_puts(out, b->text ? b->text : "");
                sb_puts(out, "\"}}");
            }
            sb_putc(out, ']');
        } else if (has_text || !has_tools) {
            json_write_escaped(out, text.data ? text.data : "");
        } else {
            sb_puts(out, "null");
        }
        sb_free(&text);

        if (m->role == PI_ROLE_ASSISTANT && has_tools) {
            sb_puts(out, ",\"tool_calls\":[");
            bool ft = true;
            for (size_t j = 0; j < m->block_count; j++) {
                const PiContentBlock *b = &m->blocks[j];
                if (b->type != PI_BLOCK_TOOL_CALL) continue;
                if (!ft) sb_putc(out, ',');
                ft = false;
                sb_puts(out, "{\"id\":");
                json_write_escaped(out, b->id);
                sb_puts(out, ",\"type\":\"function\",\"function\":{\"name\":");
                json_write_escaped(out, b->name);
                sb_puts(out, ",\"arguments\":");
                json_write_escaped(out, b->args_json ? b->args_json : "{}");
                sb_puts(out, "}}");
            }
            sb_putc(out, ']');
        }
        sb_putc(out, '}');
    }
    sb_putc(out, ']');

    if (tool_count > 0) {
        sb_puts(out, ",\"tools\":[");
        for (size_t i = 0; i < tool_count; i++) {
            if (i > 0) sb_putc(out, ',');
            sb_puts(out, "{\"type\":\"function\",\"function\":{\"name\":");
            json_write_escaped(out, tools[i].name);
            sb_puts(out, ",\"description\":");
            json_write_escaped(out, tools[i].description);
            sb_puts(out, ",\"parameters\":");
            sb_puts(out, tools[i].parameters_json_schema && tools[i].parameters_json_schema[0]
                    ? tools[i].parameters_json_schema : "{\"type\":\"object\",\"properties\":{}}");
            sb_puts(out, "}}");
        }
        sb_putc(out, ']');
    }
    sb_putc(out, '}');
}

static void build_google_request(
    const PiModelInfo *model,
    const char *system_prompt,
    const PiMessage *messages,
    size_t msg_count,
    const PiToolDef *tools,
    size_t tool_count,
    PiThinkingLevel thinking,
    StrBuf *out
) {
    sb_putc(out, '{');
    bool need_comma = false;
    if (system_prompt && system_prompt[0]) {
        sb_puts(out, "\"systemInstruction\":{\"parts\":[{\"text\":");
        json_write_escaped(out, system_prompt);
        sb_puts(out, "}]}");
        need_comma = true;
    }

    if (need_comma) sb_putc(out, ',');
    sb_puts(out, "\"contents\":[");
    for (size_t i = 0; i < msg_count; i++) {
        if (i > 0) sb_putc(out, ',');
        const PiMessage *m = &messages[i];
        sb_puts(out, "{\"role\":\"");
        sb_puts(out, m->role == PI_ROLE_ASSISTANT ? "model" : "user");
        sb_puts(out, "\",\"parts\":[");
        bool fp = true;
        for (size_t j = 0; j < m->block_count; j++) {
            const PiContentBlock *b = &m->blocks[j];
            if (b->type == PI_BLOCK_THINKING) continue;
            if (!fp) sb_putc(out, ',');
            fp = false;
            if (b->type == PI_BLOCK_TEXT) {
                sb_puts(out, "{\"text\":");
                json_write_escaped(out, b->text);
                sb_putc(out, '}');
            } else if (b->type == PI_BLOCK_TOOL_CALL) {
                sb_puts(out, "{\"functionCall\":{\"name\":");
                json_write_escaped(out, b->name);
                sb_puts(out, ",\"args\":");
                write_valid_json_obj(out, b->args_json);
                sb_puts(out, "}");
                if (b->thought_sig && b->thought_sig[0]) {
                    sb_puts(out, ",\"thoughtSignature\":");
                    json_write_escaped(out, b->thought_sig);
                } else if (pi_icontains(model->id, "gemini-3") ||
                           pi_icontains(model->id, "gemini-4") ||
                           pi_icontains(model->id, "gemini-5") ||
                           pi_icontains(model->id, "latest")) {
                    sb_puts(out, ",\"thoughtSignature\":\"skip_thought_signature_validator\"");
                }
                sb_putc(out, '}');
            } else if (b->type == PI_BLOCK_TOOL_RESULT) {
                sb_puts(out, "{\"functionResponse\":{\"name\":");
                json_write_escaped(out, b->name && b->name[0] ? b->name : "tool");
                sb_puts(out, ",\"response\":{\"output\":");
                json_write_escaped(out, b->text);
                if (b->is_error) sb_puts(out, ",\"isError\":true");
                sb_puts(out, "}}}");
            } else if (b->type == PI_BLOCK_IMAGE) {
                sb_puts(out, "{\"inlineData\":{\"mimeType\":");
                json_write_escaped(out, b->mime_type ? b->mime_type : "image/png");
                sb_puts(out, ",\"data\":");
                json_write_escaped(out, b->text ? b->text : "");
                sb_puts(out, "}}");
            }
        }
        if (fp) {
            sb_puts(out, "{\"text\":\" \"}");
        }
        sb_puts(out, "]}");
    }
    sb_putc(out, ']');

    if (tool_count > 0) {
        sb_puts(out, ",\"tools\":[{\"functionDeclarations\":[");
        for (size_t i = 0; i < tool_count; i++) {
            if (i > 0) sb_putc(out, ',');
            sb_puts(out, "{\"name\":");
            json_write_escaped(out, tools[i].name);
            sb_puts(out, ",\"description\":");
            json_write_escaped(out, tools[i].description);
            sb_puts(out, ",\"parameters\":");
            sb_puts(out, tools[i].parameters_json_schema && tools[i].parameters_json_schema[0]
                    ? tools[i].parameters_json_schema : "{\"type\":\"object\",\"properties\":{}}");
            sb_putc(out, '}');
        }
        sb_puts(out, "]}]");
    }

    if (model->supports_thinking) {
        bool use_level = pi_icontains(model->id, "gemini-3") ||
                         pi_icontains(model->id, "gemini-4") ||
                         pi_icontains(model->id, "gemini-5") ||
                         pi_icontains(model->id, "gemini-pro-latest") ||
                         pi_icontains(model->id, "gemini-flash-latest");
        if (use_level) {
            if (thinking == PI_THINK_OFF) {
                const char *min_lvl = pi_icontains(model->id, "flash-lite") ? "minimal" : "low";
                sb_printf(out, ",\"generationConfig\":{\"thinkingConfig\":{\"thinkingLevel\":\"%s\"}}", min_lvl);
            } else {
                const char *lvl = (thinking == PI_THINK_MINIMAL)
                    ? (pi_icontains(model->id, "flash-lite") ? "minimal" : "low")
                    : (thinking == PI_THINK_LOW) ? "low"
                    : (thinking == PI_THINK_MEDIUM) ? "medium"
                    : "high";
                sb_printf(out, ",\"generationConfig\":{\"thinkingConfig\":{\"thinkingLevel\":\"%s\",\"includeThoughts\":true}}", lvl);
            }
        } else {
            if (thinking == PI_THINK_OFF) {
                int min_b = pi_icontains(model->id, "pro") ? 128 : 0;
                sb_printf(out, ",\"generationConfig\":{\"thinkingConfig\":{\"thinkingBudget\":%d}}", min_b);
            } else {
                sb_printf(out, ",\"generationConfig\":{\"thinkingConfig\":{\"thinkingBudget\":%d,\"includeThoughts\":true}}", thinking_budget(thinking));
            }
        }
    }
    sb_putc(out, '}');
}

static void build_bedrock_request(
    const PiModelInfo *model,
    const char *system_prompt,
    const PiMessage *messages,
    size_t msg_count,
    const PiToolDef *tools,
    size_t tool_count,
    StrBuf *out
) {
    int max_tok = (model && model->max_output > 0) ? model->max_output : 4096;
    sb_printf(out, "{\"inferenceConfig\":{\"maxTokens\":%d}", max_tok);
    if (system_prompt && system_prompt[0]) {
        sb_puts(out, ",\"system\":[{\"text\":");
        json_write_escaped(out, system_prompt);
        sb_puts(out, "}]");
    }
    sb_puts(out, ",\"messages\":[");
    bool first_m = true;
    for (size_t i = 0; i < msg_count; i++) {
        const PiMessage *m = &messages[i];
        if (!first_m) sb_putc(out, ',');
        first_m = false;
        sb_printf(out, "{\"role\":\"%s\",\"content\":[",
            m->role == PI_ROLE_ASSISTANT ? "assistant" : "user");
        bool first_c = true;
        for (size_t j = 0; j < m->block_count; j++) {
            const PiContentBlock *b = &m->blocks[j];
            if (b->type == PI_BLOCK_THINKING) continue;
            if (!first_c) sb_putc(out, ',');
            first_c = false;
            if (b->type == PI_BLOCK_TEXT) {
                sb_puts(out, "{\"text\":");
                json_write_escaped(out, b->text ? b->text : "");
                sb_putc(out, '}');
            } else if (b->type == PI_BLOCK_TOOL_CALL) {
                sb_puts(out, "{\"toolUse\":{\"toolUseId\":");
                json_write_escaped(out, b->id ? b->id : "call_1");
                sb_puts(out, ",\"name\":");
                json_write_escaped(out, b->name ? b->name : "");
                sb_puts(out, ",\"input\":");
                write_valid_json_obj(out, b->args_json);
                sb_puts(out, "}}");
            } else if (b->type == PI_BLOCK_TOOL_RESULT) {
                sb_puts(out, "{\"toolResult\":{\"toolUseId\":");
                json_write_escaped(out, b->id ? b->id : "call_1");
                sb_puts(out, ",\"content\":[{\"text\":");
                json_write_escaped(out, b->text ? b->text : "");
                sb_printf(out, "}],\"status\":\"%s\"}}", b->is_error ? "error" : "success");
            } else if (b->type == PI_BLOCK_IMAGE) {
                const char *fmt = (b->mime_type && strstr(b->mime_type, "jpeg")) ? "jpeg"
                                : (b->mime_type && strstr(b->mime_type, "webp")) ? "webp"
                                : (b->mime_type && strstr(b->mime_type, "gif")) ? "gif" : "png";
                sb_printf(out, "{\"image\":{\"format\":\"%s\",\"source\":{\"bytes\":", fmt);
                json_write_escaped(out, b->text ? b->text : "");
                sb_puts(out, "}}}");
            }
        }
        if (first_c) {
            sb_puts(out, "{\"text\":\" \"}");
        }
        sb_puts(out, "]}");
    }
    sb_putc(out, ']');
    if (tool_count > 0) {
        sb_puts(out, ",\"toolConfig\":{\"tools\":[");
        for (size_t i = 0; i < tool_count; i++) {
            if (i > 0) sb_putc(out, ',');
            sb_puts(out, "{\"toolSpec\":{\"name\":");
            json_write_escaped(out, tools[i].name);
            sb_puts(out, ",\"description\":");
            json_write_escaped(out, tools[i].description ? tools[i].description : "");
            sb_puts(out, ",\"inputSchema\":{\"json\":");
            sb_puts(out, tools[i].parameters_json_schema && tools[i].parameters_json_schema[0]
                    ? tools[i].parameters_json_schema : "{\"type\":\"object\",\"properties\":{}}");
            sb_puts(out, "}}}");
        }
        sb_puts(out, "]}");
    }
    sb_putc(out, '}');
}

double pi_calculate_usage_cost(const PiModelInfo *model, const PiUsage *u) {
    if (!model || !u) return 0.0;
    double in_rate = model->input_cost_per_m;
    double out_rate = model->output_cost_per_m;
    if (model->wire == PI_WIRE_ANTHROPIC) {
        /* Anthropic input_tokens excludes cached tokens; read = 0.1x, write = 1.25x. */
        double cache_read_rate = in_rate * 0.10;
        double cache_write_rate = in_rate * 1.25;
        return ((double)u->input_tokens * in_rate +
                (double)u->cache_read_tokens * cache_read_rate +
                (double)u->cache_write_tokens * cache_write_rate +
                (double)u->output_tokens * out_rate) / 1000000.0;
    }
    /* OpenAI / Responses / Google / Bedrock: input_tokens includes cache_read_tokens. */
    int64_t cached = u->cache_read_tokens;
    if (cached < 0) cached = 0;
    if (cached > u->input_tokens) cached = u->input_tokens;
    int64_t uncached_in = u->input_tokens - cached;
    double cache_mult = 0.50;
    if (model->wire == PI_WIRE_OPENAI_RESPONSES ||
        model->wire == PI_WIRE_GOOGLE ||
        (model->provider && strcmp(model->provider, "deepseek") == 0) ||
        (model->provider && strcmp(model->provider, "openai") == 0 && is_openai_responses_model(model->id))) {
        cache_mult = 0.10;
    } else if (model->provider && strcmp(model->provider, "openai") == 0 &&
               model->id && starts_with_ci_local(model->id, "gpt-4.1")) {
        cache_mult = 0.25;
    }
    return ((double)uncached_in * in_rate +
            (double)cached * (in_rate * cache_mult) +
            (double)u->output_tokens * out_rate) / 1000000.0;
}

bool pi_bedrock_parse_response(
    const char *json_str,
    const PiModelInfo *model,
    PiMessage *assistant_out,
    PiUsage *usage_out,
    char **stop_reason_out,
    StrBuf *err_buf
) {
    char jerr[128];
    JsonVal *root = json_parse(json_str ? json_str : "", jerr, sizeof(jerr));
    if (!root) {
        if (err_buf) sb_printf(err_buf, "invalid Bedrock response JSON: %s", jerr);
        return false;
    }
    if (assistant_out) pi_msg_init(assistant_out, PI_ROLE_ASSISTANT);
    JsonVal *output = json_obj_get(root, "output");
    JsonVal *msg = json_obj_get(output, "message");
    JsonVal *content = json_obj_get(msg, "content");
    size_t cl = json_arr_len(content);
    for (size_t i = 0; i < cl; i++) {
        JsonVal *blk = json_arr_get(content, i);
        const char *txt = json_get_str(blk, "text", NULL);
        if (txt && assistant_out) pi_msg_add_text(assistant_out, txt);
        JsonVal *tu = json_obj_get(blk, "toolUse");
        if (tu && assistant_out) {
            JsonVal *inp = json_obj_get(tu, "input");
            StrBuf asb; sb_init(&asb);
            if (inp) json_stringify(inp, &asb);
            else sb_puts(&asb, "{}");
            pi_msg_add_tool_call(assistant_out,
                json_get_str(tu, "toolUseId", "call_1"),
                json_get_str(tu, "name", ""),
                asb.data);
            sb_free(&asb);
        }
    }
    JsonVal *usage = json_obj_get(root, "usage");
    if (usage && usage_out) {
        memset(usage_out, 0, sizeof(*usage_out));
        usage_out->input_tokens = (int64_t)json_get_num(usage, "inputTokens", 0);
        usage_out->output_tokens = (int64_t)json_get_num(usage, "outputTokens", 0);
        if (model) {
            usage_out->cost_usd = pi_calculate_usage_cost(model, usage_out);
        }
    }
    if (stop_reason_out) {
        *stop_reason_out = pi_strdup(json_get_str(root, "stopReason", "stop"));
    }
    json_free(root);
    return true;
}

static void build_openai_responses_request(
    const PiModelInfo *model,
    const char *system_prompt,
    const PiMessage *messages,
    size_t msg_count,
    const PiToolDef *tools,
    size_t tool_count,
    PiThinkingLevel thinking,
    StrBuf *out
) {
    sb_puts(out, "{\"model\":");
    json_write_escaped(out, model->id);
    sb_puts(out, ",\"store\":false,\"stream\":true");
    if (tool_count > 0) {
        sb_puts(out, ",\"tool_choice\":\"auto\",\"parallel_tool_calls\":true");
    }

    if (system_prompt && system_prompt[0]) {
        sb_puts(out, ",\"instructions\":");
        json_write_escaped(out, system_prompt);
    }
    if (model->supports_thinking && thinking != PI_THINK_OFF) {
        const char *eff = (thinking == PI_THINK_MINIMAL || thinking == PI_THINK_LOW) ? "low"
                        : (thinking == PI_THINK_MEDIUM) ? "medium" : "high";
        sb_printf(out, ",\"reasoning\":{\"effort\":\"%s\"}", eff);
    }
    if (tool_count > 0) {
        sb_puts(out, ",\"tools\":[");
        for (size_t i = 0; i < tool_count; i++) {
            if (i > 0) sb_putc(out, ',');
            sb_puts(out, "{\"type\":\"function\",\"name\":");
            json_write_escaped(out, tools[i].name);
            sb_puts(out, ",\"description\":");
            json_write_escaped(out, tools[i].description);
            sb_puts(out, ",\"parameters\":");
            sb_puts(out, tools[i].parameters_json_schema && tools[i].parameters_json_schema[0]
                    ? tools[i].parameters_json_schema : "{\"type\":\"object\",\"properties\":{}}");
            sb_putc(out, '}');
        }
        sb_putc(out, ']');
    }

    sb_puts(out, ",\"input\":[");
    bool first_item = true;
    for (size_t i = 0; i < msg_count; i++) {
        const PiMessage *m = &messages[i];
        if (m->role == PI_ROLE_USER) {
            if (!first_item) sb_putc(out, ',');
            first_item = false;
            sb_puts(out, "{\"role\":\"user\",\"content\":[");
            bool first_c = true;
            for (size_t j = 0; j < m->block_count; j++) {
                const PiContentBlock *b = &m->blocks[j];
                if (b->type == PI_BLOCK_TEXT) {
                    if (!first_c) sb_putc(out, ',');
                    first_c = false;
                    sb_puts(out, "{\"type\":\"input_text\",\"text\":");
                    json_write_escaped(out, b->text ? b->text : "");
                    sb_putc(out, '}');
                } else if (b->type == PI_BLOCK_IMAGE && b->text && b->text[0]) {
                    if (!first_c) sb_putc(out, ',');
                    first_c = false;
                    sb_puts(out, "{\"type\":\"input_image\",\"image_url\":\"data:");
                    sb_puts(out, (b->mime_type && b->mime_type[0]) ? b->mime_type : "image/png");
                    sb_puts(out, ";base64,");
                    sb_puts(out, b->text);
                    sb_puts(out, "\"}");
                }
            }
            sb_puts(out, "]}");
        } else if (m->role == PI_ROLE_ASSISTANT) {
            StrBuf txt; sb_init(&txt);
            for (size_t j = 0; j < m->block_count; j++) {
                if (m->blocks[j].type == PI_BLOCK_TEXT && m->blocks[j].text) {
                    sb_puts(&txt, m->blocks[j].text);
                }
            }
            if (txt.len > 0) {
                if (!first_item) sb_putc(out, ',');
                first_item = false;
                sb_puts(out, "{\"type\":\"message\",\"role\":\"assistant\",\"content\":[{\"type\":\"output_text\",\"text\":");
                json_write_escaped(out, txt.data);
                sb_puts(out, "}]}");
            }
            sb_free(&txt);
            for (size_t j = 0; j < m->block_count; j++) {
                const PiContentBlock *b = &m->blocks[j];
                if (b->type != PI_BLOCK_TOOL_CALL) continue;
                if (!first_item) sb_putc(out, ',');
                first_item = false;
                sb_puts(out, "{\"type\":\"function_call\",\"call_id\":");
                json_write_escaped(out, b->id ? b->id : "call_1");
                sb_puts(out, ",\"name\":");
                json_write_escaped(out, b->name ? b->name : "");
                sb_puts(out, ",\"arguments\":");
                json_write_escaped(out, b->args_json && b->args_json[0] ? b->args_json : "{}");
                sb_putc(out, '}');
            }
        } else if (m->role == PI_ROLE_TOOL) {
            bool has_imgs = false;
            for (size_t j = 0; j < m->block_count; j++) {
                const PiContentBlock *b = &m->blocks[j];
                if (b->type == PI_BLOCK_IMAGE && b->text && b->text[0]) {
                    has_imgs = true;
                    continue;
                }
                if (b->type != PI_BLOCK_TOOL_RESULT) continue;
                if (!first_item) sb_putc(out, ',');
                first_item = false;
                sb_puts(out, "{\"type\":\"function_call_output\",\"call_id\":");
                json_write_escaped(out, b->id ? b->id : "call_1");
                sb_puts(out, ",\"output\":");
                json_write_escaped(out, b->text ? b->text : "");
                sb_putc(out, '}');
            }
            if (has_imgs) {
                if (!first_item) sb_putc(out, ',');
                first_item = false;
                sb_puts(out, "{\"role\":\"user\",\"content\":[{\"type\":\"input_text\",\"text\":\"[Image(s) returned by tool]\"}");
                for (size_t j = 0; j < m->block_count; j++) {
                    const PiContentBlock *b = &m->blocks[j];
                    if (b->type != PI_BLOCK_IMAGE || !b->text || !b->text[0]) continue;
                    sb_puts(out, ",{\"type\":\"input_image\",\"image_url\":\"data:");
                    sb_puts(out, (b->mime_type && b->mime_type[0]) ? b->mime_type : "image/png");
                    sb_puts(out, ";base64,");
                    sb_puts(out, b->text);
                    sb_puts(out, "\"}");
                }
                sb_puts(out, "]}");
            }
        }
    }
    sb_puts(out, "]}");
}

void pi_build_request_json(
    const PiModelInfo *model,
    const char *system_prompt,
    const PiMessage *messages,
    size_t msg_count,
    const PiToolDef *tools,
    size_t tool_count,
    PiThinkingLevel thinking,
    StrBuf *out
) {
    sb_reserve(out, msg_count * 128 + 4096);
    if (model->wire == PI_WIRE_BEDROCK) {
        build_bedrock_request(model, system_prompt, messages, msg_count, tools, tool_count, out);
    } else if (model->wire == PI_WIRE_OPENAI_RESPONSES) {
        build_openai_responses_request(model, system_prompt, messages, msg_count, tools, tool_count, thinking, out);
    } else if (model->wire == PI_WIRE_ANTHROPIC) {
        build_anthropic_request(model, system_prompt, messages, msg_count, tools, tool_count, thinking, out);
    } else if (model->wire == PI_WIRE_GOOGLE) {
        build_google_request(model, system_prompt, messages, msg_count, tools, tool_count, thinking, out);
    } else {
        build_openai_request(model, system_prompt, messages, msg_count, tools, tool_count, thinking, out);
    }
}

/* ---------- SSE Stream Accumulator & Decoders ---------- */

#define PI_MAX_ACC_ITEMS 4096

static bool ensure_acc_tool(PiStreamAccumulator *acc, size_t idx) {
    if (idx >= PI_MAX_ACC_ITEMS) return false;
    if (idx < acc->tool_cap) return true;
    size_t ncap = acc->tool_cap ? acc->tool_cap : 32;
    while (ncap <= idx) {
        ncap *= 2;
        if (ncap > PI_MAX_ACC_ITEMS) ncap = PI_MAX_ACC_ITEMS;
    }
    PiAccTool *nt = (PiAccTool *)realloc(acc->tools, ncap * sizeof(PiAccTool));
    if (!nt) return false;
    for (size_t i = acc->tool_cap; i < ncap; i++) {
        memset(&nt[i], 0, sizeof(PiAccTool));
        sb_init(&nt[i].args);
    }
    acc->tools = nt;
    acc->tool_cap = ncap;
    return true;
}

static bool ensure_anthropic_block(PiStreamAccumulator *acc, size_t idx) {
    if (idx >= PI_MAX_ACC_ITEMS) return false;
    if (idx < acc->anthropic_block_cap) return true;
    size_t ncap = acc->anthropic_block_cap ? acc->anthropic_block_cap : 32;
    while (ncap <= idx) {
        ncap *= 2;
        if (ncap > PI_MAX_ACC_ITEMS) ncap = PI_MAX_ACC_ITEMS;
    }
    int *nb = (int *)realloc(acc->anthropic_block_type, ncap * sizeof(int));
    if (!nb) return false;
    int *ni = (int *)realloc(acc->anthropic_tool_idx, ncap * sizeof(int));
    if (!ni) {
        acc->anthropic_block_type = nb;
        return false;
    }
    for (size_t i = acc->anthropic_block_cap; i < ncap; i++) {
        nb[i] = 0;
        ni[i] = -1;
    }
    acc->anthropic_block_type = nb;
    acc->anthropic_tool_idx = ni;
    acc->anthropic_block_cap = ncap;
    return true;
}

void pi_stream_acc_init(PiStreamAccumulator *acc, PiWireFormat wire, const PiStreamCallbacks *cbs) {
    memset(acc, 0, sizeof(*acc));
    acc->wire = wire;
    pi_msg_init(&acc->assistant_msg, PI_ROLE_ASSISTANT);
    if (cbs) acc->cbs = *cbs;
    sb_init(&acc->text_buf);
    sb_init(&acc->think_buf);
}

void pi_stream_acc_free(PiStreamAccumulator *acc) {
    pi_msg_free(&acc->assistant_msg);
    free(acc->stop_reason);
    sb_free(&acc->text_buf);
    sb_free(&acc->think_buf);
    for (size_t i = 0; i < acc->tool_cap; i++) {
        free(acc->tools[i].id);
        free(acc->tools[i].name);
        free(acc->tools[i].thought_sig);
        sb_free(&acc->tools[i].args);
    }
    free(acc->tools);
    free(acc->anthropic_block_type);
    free(acc->anthropic_tool_idx);
}

static void feed_anthropic_sse(PiStreamAccumulator *acc, const char *event, const char *data) {
    if (!data || !data[0]) return;
    char err[128];
    JsonVal *root = json_parse(data, err, sizeof(err));
    if (!root) return;

    const char *type = json_get_str(root, "type", event ? event : "");
    if (strcmp(type, "error") == 0) {
        JsonVal *e = json_obj_get(root, "error");
        const char *m = json_get_str(e, "message", "Anthropic stream error");
        snprintf(acc->err_msg, sizeof(acc->err_msg), "%s", m);
    } else if (strcmp(type, "message_start") == 0) {
        JsonVal *msg = json_obj_get(root, "message");
        JsonVal *u = json_obj_get(msg, "usage");
        if (u) {
            acc->usage.input_tokens = (int64_t)json_get_num(u, "input_tokens", (double)acc->usage.input_tokens);
            acc->usage.cache_read_tokens = (int64_t)json_get_num(u, "cache_read_input_tokens", (double)acc->usage.cache_read_tokens);
            acc->usage.cache_write_tokens = (int64_t)json_get_num(u, "cache_creation_input_tokens", (double)acc->usage.cache_write_tokens);
        }
    } else if (strcmp(type, "content_block_start") == 0) {
        int idx = (int)json_get_num(root, "index", 0);
        JsonVal *cb = json_obj_get(root, "content_block");
        const char *bt = json_get_str(cb, "type", "");
        if (idx >= 0 && ensure_anthropic_block(acc, (size_t)idx)) {
            if (strcmp(bt, "thinking") == 0) {
                acc->anthropic_block_type[idx] = 1;
            } else if (strcmp(bt, "tool_use") == 0) {
                acc->anthropic_block_type[idx] = 2;
                size_t ti = acc->tool_count;
                if (ensure_acc_tool(acc, ti)) {
                    acc->tool_count++;
                    acc->anthropic_tool_idx[idx] = (int)ti;
                    acc->tools[ti].active = true;
                    free(acc->tools[ti].id);
                    free(acc->tools[ti].name);
                    acc->tools[ti].id = pi_strdup(json_get_str(cb, "id", ""));
                    acc->tools[ti].name = pi_strdup(json_get_str(cb, "name", ""));
                    if (acc->cbs.on_tool_call_delta) {
                        acc->cbs.on_tool_call_delta((int)ti, acc->tools[ti].id, acc->tools[ti].name, "", acc->cbs.userdata);
                    }
                }
            } else {
                acc->anthropic_block_type[idx] = 0;
            }
        }
    } else if (strcmp(type, "content_block_delta") == 0) {
        int idx = (int)json_get_num(root, "index", 0);
        JsonVal *d = json_obj_get(root, "delta");
        const char *dt = json_get_str(d, "type", "");
        if (strcmp(dt, "text_delta") == 0) {
            const char *txt = json_get_str(d, "text", "");
            if (txt[0]) {
                sb_puts(&acc->text_buf, txt);
                if (acc->cbs.on_text_delta) acc->cbs.on_text_delta(txt, acc->cbs.userdata);
            }
        } else if (strcmp(dt, "thinking_delta") == 0) {
            const char *txt = json_get_str(d, "thinking", "");
            if (txt[0]) {
                sb_puts(&acc->think_buf, txt);
                if (acc->cbs.on_thinking_delta) acc->cbs.on_thinking_delta(txt, acc->cbs.userdata);
            }
        } else if (strcmp(dt, "input_json_delta") == 0 && idx >= 0 && (size_t)idx < acc->anthropic_block_cap) {
            int ti = acc->anthropic_tool_idx[idx];
            const char *pj = json_get_str(d, "partial_json", "");
            if (ti >= 0 && (size_t)ti < acc->tool_cap && pj[0]) {
                sb_puts(&acc->tools[ti].args, pj);
                if (acc->cbs.on_tool_call_delta) {
                    acc->cbs.on_tool_call_delta(ti, acc->tools[ti].id, acc->tools[ti].name, pj, acc->cbs.userdata);
                }
            }
        }
    } else if (strcmp(type, "message_delta") == 0) {
        JsonVal *d = json_obj_get(root, "delta");
        const char *sr = json_get_str(d, "stop_reason", NULL);
        if (sr) {
            free(acc->stop_reason);
            acc->stop_reason = pi_strdup(sr);
        }
        JsonVal *u = json_obj_get(root, "usage");
        if (u) {
            acc->usage.output_tokens = (int64_t)json_get_num(u, "output_tokens", (double)acc->usage.output_tokens);
        }
    }
    json_free(root);
}

static void feed_openai_sse(PiStreamAccumulator *acc, const char *data) {
    if (!data || !data[0]) return;
    if (strcmp(data, "[DONE]") == 0) return;
    char err[128];
    JsonVal *root = json_parse(data, err, sizeof(err));
    if (!root) return;

    JsonVal *e = json_obj_get(root, "error");
    if (e) {
        const char *m = json_get_str(e, "message", "OpenAI stream error");
        snprintf(acc->err_msg, sizeof(acc->err_msg), "%s", m);
        json_free(root);
        return;
    }

    JsonVal *u = json_obj_get(root, "usage");
    if (u) {
        acc->usage.input_tokens = (int64_t)json_get_num(u, "prompt_tokens", (double)acc->usage.input_tokens);
        acc->usage.output_tokens = (int64_t)json_get_num(u, "completion_tokens", (double)acc->usage.output_tokens);
        JsonVal *det = json_obj_get(u, "prompt_tokens_details");
        if (det) {
            acc->usage.cache_read_tokens = (int64_t)json_get_num(det, "cached_tokens", 0);
        }
        if (acc->usage.cache_read_tokens == 0) {
            int64_t cached = (int64_t)json_get_num(u, "cached_tokens", 0);
            if (cached == 0) cached = (int64_t)json_get_num(u, "cache_read_input_tokens", 0);
            if (cached > 0) acc->usage.cache_read_tokens = cached;
        }
    }

    JsonVal *choices = json_obj_get(root, "choices");
    JsonVal *c0 = json_arr_get(choices, 0);
    if (c0) {
        const char *fr = json_get_str(c0, "finish_reason", NULL);
        if (fr) {
            free(acc->stop_reason);
            acc->stop_reason = pi_strdup(fr);
        }
        JsonVal *delta = json_obj_get(c0, "delta");
        if (delta) {
            const char *rc = json_get_str(delta, "reasoning_content", NULL);
            if (rc && rc[0]) {
                sb_puts(&acc->think_buf, rc);
                if (acc->cbs.on_thinking_delta) acc->cbs.on_thinking_delta(rc, acc->cbs.userdata);
            }
            const char *content = json_get_str(delta, "content", NULL);
            if (content && content[0]) {
                sb_puts(&acc->text_buf, content);
                if (acc->cbs.on_text_delta) acc->cbs.on_text_delta(content, acc->cbs.userdata);
            }
            JsonVal *tcs = json_obj_get(delta, "tool_calls");
            size_t tlen = json_arr_len(tcs);
            for (size_t i = 0; i < tlen; i++) {
                JsonVal *tc = json_arr_get(tcs, i);
                int idx = (int)json_get_num(tc, "index", (double)i);
                if (idx < 0 || !ensure_acc_tool(acc, (size_t)idx)) continue;
                if ((size_t)(idx + 1) > acc->tool_count) acc->tool_count = (size_t)(idx + 1);
                acc->tools[idx].active = true;
                const char *id = json_get_str(tc, "id", NULL);
                if (id && id[0]) {
                    free(acc->tools[idx].id);
                    acc->tools[idx].id = pi_strdup(id);
                }
                JsonVal *fn = json_obj_get(tc, "function");
                const char *name = json_get_str(fn, "name", NULL);
                if (name && name[0]) {
                    free(acc->tools[idx].name);
                    acc->tools[idx].name = pi_strdup(name);
                }
                const char *args = json_get_str(fn, "arguments", NULL);
                if (args && args[0]) sb_puts(&acc->tools[idx].args, args);
                if (acc->cbs.on_tool_call_delta) {
                    acc->cbs.on_tool_call_delta(idx, acc->tools[idx].id, acc->tools[idx].name, args ? args : "", acc->cbs.userdata);
                }
            }
        }
    }
    json_free(root);
}

static void feed_google_sse(PiStreamAccumulator *acc, const char *data) {
    if (!data || !data[0]) return;
    char err[128];
    JsonVal *root = json_parse(data, err, sizeof(err));
    if (!root) return;

    JsonVal *e = json_obj_get(root, "error");
    if (e) {
        const char *m = json_get_str(e, "message", "Gemini stream error");
        snprintf(acc->err_msg, sizeof(acc->err_msg), "%s", m);
        json_free(root);
        return;
    }

    JsonVal *um = json_obj_get(root, "usageMetadata");
    if (um) {
        acc->usage.input_tokens = (int64_t)json_get_num(um, "promptTokenCount", (double)acc->usage.input_tokens);
        int64_t cands_tok = (int64_t)json_get_num(um, "candidatesTokenCount", 0);
        int64_t thoughts_tok = (int64_t)json_get_num(um, "thoughtsTokenCount", 0);
        if (cands_tok > 0 || thoughts_tok > 0) {
            acc->usage.output_tokens = cands_tok + thoughts_tok;
        }
        int64_t cached_tok = (int64_t)json_get_num(um, "cachedContentTokenCount", -1);
        if (cached_tok >= 0) {
            acc->usage.cache_read_tokens = cached_tok;
        }
    }

    JsonVal *cands = json_obj_get(root, "candidates");
    JsonVal *c0 = json_arr_get(cands, 0);
    if (c0) {
        const char *fr = json_get_str(c0, "finishReason", NULL);
        if (fr) {
            free(acc->stop_reason);
            acc->stop_reason = pi_strdup(fr);
        }
        JsonVal *content = json_obj_get(c0, "content");
        JsonVal *parts = json_obj_get(content, "parts");
        size_t plen = json_arr_len(parts);
        for (size_t i = 0; i < plen; i++) {
            JsonVal *part = json_arr_get(parts, i);
            bool thought = json_get_bool(part, "thought", false);
            const char *txt = json_get_str(part, "text", NULL);
            if (txt && txt[0]) {
                if (thought) {
                    sb_puts(&acc->think_buf, txt);
                    if (acc->cbs.on_thinking_delta) acc->cbs.on_thinking_delta(txt, acc->cbs.userdata);
                } else {
                    sb_puts(&acc->text_buf, txt);
                    if (acc->cbs.on_text_delta) acc->cbs.on_text_delta(txt, acc->cbs.userdata);
                }
            }
            JsonVal *fc = json_obj_get(part, "functionCall");
            if (fc) {
                size_t ti = acc->tool_count;
                if (ensure_acc_tool(acc, ti)) {
                    acc->tool_count++;
                    acc->tools[ti].active = true;
                    char idbuf[32];
                    snprintf(idbuf, sizeof(idbuf), "call_g_%zu", ti + 1);
                    acc->tools[ti].id = pi_strdup(idbuf);
                    acc->tools[ti].name = pi_strdup(json_get_str(fc, "name", ""));
                    const char *tsig = json_get_str(part, "thoughtSignature", NULL);
                    if (!tsig) tsig = json_get_str(fc, "thoughtSignature", NULL);
                    free(acc->tools[ti].thought_sig);
                    acc->tools[ti].thought_sig = (tsig && tsig[0]) ? pi_strdup(tsig) : NULL;
                    JsonVal *args = json_obj_get(fc, "args");
                    if (args) json_stringify(args, &acc->tools[ti].args);
                    else sb_puts(&acc->tools[ti].args, "{}");
                    if (acc->cbs.on_tool_call_delta) {
                        acc->cbs.on_tool_call_delta((int)ti, acc->tools[ti].id, acc->tools[ti].name,
                            acc->tools[ti].args.data ? acc->tools[ti].args.data : "{}", acc->cbs.userdata);
                    }
                }
            }
        }
    }
    json_free(root);
}

static void feed_openai_responses_sse(PiStreamAccumulator *acc, const char *data) {
    if (!data || !data[0] || strcmp(data, "[DONE]") == 0) return;
    char err[128];
    JsonVal *root = json_parse(data, err, sizeof(err));
    if (!root) return;

    const char *type = json_get_str(root, "type", "");
    if (strcmp(type, "error") == 0) {
        JsonVal *e = json_obj_get(root, "error");
        const char *msg = e ? json_get_str(e, "message", NULL) : json_get_str(root, "message", NULL);
        snprintf(acc->err_msg, sizeof(acc->err_msg), "%s", msg && msg[0] ? msg : "OpenAI Responses error");
    } else if (strcmp(type, "response.failed") == 0) {
        JsonVal *r = json_obj_get(root, "response");
        JsonVal *e = r ? json_obj_get(r, "error") : NULL;
        snprintf(acc->err_msg, sizeof(acc->err_msg), "%s", json_get_str(e, "message", "OpenAI Responses failed"));
    } else if (strcmp(type, "response.output_text.delta") == 0) {
        const char *d = json_get_str(root, "delta", "");
        if (d[0]) {
            sb_puts(&acc->text_buf, d);
            if (acc->cbs.on_text_delta) acc->cbs.on_text_delta(d, acc->cbs.userdata);
        }
    } else if (strcmp(type, "response.reasoning_summary_text.delta") == 0 ||
               strcmp(type, "response.reasoning_text.delta") == 0) {
        const char *d = json_get_str(root, "delta", "");
        if (d[0]) {
            sb_puts(&acc->think_buf, d);
            if (acc->cbs.on_thinking_delta) acc->cbs.on_thinking_delta(d, acc->cbs.userdata);
        }
    } else if (strcmp(type, "response.output_item.added") == 0) {
        int out_idx = (int)json_get_num(root, "output_index", 0);
        JsonVal *item = json_obj_get(root, "item");
        if (item && strcmp(json_get_str(item, "type", ""), "function_call") == 0 &&
            out_idx >= 0 && ensure_anthropic_block(acc, (size_t)out_idx)) {
            size_t ti = acc->tool_count;
            if (ensure_acc_tool(acc, ti)) {
                acc->tool_count++;
                acc->anthropic_tool_idx[out_idx] = (int)ti;
                acc->tools[ti].active = true;
                const char *cid = json_get_str(item, "call_id", NULL);
                if (!cid || !cid[0]) cid = json_get_str(item, "id", "");
                free(acc->tools[ti].id);
                free(acc->tools[ti].name);
                acc->tools[ti].id = pi_strdup(cid);
                acc->tools[ti].name = pi_strdup(json_get_str(item, "name", ""));
                if (acc->cbs.on_tool_call_delta) {
                    acc->cbs.on_tool_call_delta((int)ti, acc->tools[ti].id, acc->tools[ti].name, "", acc->cbs.userdata);
                }
            }
        }
    } else if (strcmp(type, "response.function_call_arguments.delta") == 0) {
        int out_idx = (int)json_get_num(root, "output_index", 0);
        const char *d = json_get_str(root, "delta", "");
        if (out_idx >= 0 && (size_t)out_idx < acc->anthropic_block_cap && d[0]) {
            int ti = acc->anthropic_tool_idx[out_idx];
            if (ti >= 0 && (size_t)ti < acc->tool_cap) {
                sb_puts(&acc->tools[ti].args, d);
                if (acc->cbs.on_tool_call_delta) {
                    acc->cbs.on_tool_call_delta(ti, acc->tools[ti].id, acc->tools[ti].name, d, acc->cbs.userdata);
                }
            }
        }
    } else if (strcmp(type, "response.function_call_arguments.done") == 0) {
        int out_idx = (int)json_get_num(root, "output_index", 0);
        const char *args = json_get_str(root, "arguments", "");
        if (out_idx >= 0 && (size_t)out_idx < acc->anthropic_block_cap && args[0]) {
            int ti = acc->anthropic_tool_idx[out_idx];
            if (ti >= 0 && (size_t)ti < acc->tool_cap && acc->tools[ti].args.len == 0) {
                sb_puts(&acc->tools[ti].args, args);
            }
        }
    } else if (strcmp(type, "response.completed") == 0) {
        JsonVal *r = json_obj_get(root, "response");
        JsonVal *u = r ? json_obj_get(r, "usage") : NULL;
        if (u) {
            acc->usage.input_tokens = (int64_t)json_get_num(u, "input_tokens", 0);
            acc->usage.output_tokens = (int64_t)json_get_num(u, "output_tokens", 0);
            JsonVal *det = json_obj_get(u, "input_tokens_details");
            if (det) acc->usage.cache_read_tokens = (int64_t)json_get_num(det, "cached_tokens", 0);
        }
        free(acc->stop_reason);
        acc->stop_reason = pi_strdup(acc->tool_count > 0 ? "tool_use" : "stop");
    }
    json_free(root);
}

void pi_stream_acc_feed_sse(PiStreamAccumulator *acc, const char *event, const char *data) {
    if (acc->cbs.on_raw_event) acc->cbs.on_raw_event(event, data, acc->cbs.userdata);
    if (acc->wire == PI_WIRE_ANTHROPIC) feed_anthropic_sse(acc, event, data);
    else if (acc->wire == PI_WIRE_OPENAI_RESPONSES) feed_openai_responses_sse(acc, data);
    else if (acc->wire == PI_WIRE_GOOGLE) feed_google_sse(acc, data);
    else feed_openai_sse(acc, data);
}

void pi_stream_acc_finalize(PiStreamAccumulator *acc, const PiModelInfo *model) {
    if (acc->think_buf.len > 0) {
        pi_msg_add_thinking(&acc->assistant_msg, acc->think_buf.data);
    }
    if (acc->text_buf.len > 0) {
        pi_msg_add_text(&acc->assistant_msg, acc->text_buf.data);
    }
    for (size_t i = 0; i < acc->tool_count && i < acc->tool_cap; i++) {
        if (!acc->tools[i].active) continue;
        char fallback_id[32];
        snprintf(fallback_id, sizeof(fallback_id), "call_%zu", i + 1);
        const char *id = (acc->tools[i].id && acc->tools[i].id[0]) ? acc->tools[i].id : fallback_id;
        const char *name = acc->tools[i].name ? acc->tools[i].name : "";
        const char *args = (acc->tools[i].args.data && acc->tools[i].args.len > 0) ? acc->tools[i].args.data : "{}";
        StrBuf safe_args;
        sb_init(&safe_args);
        if (is_valid_json_obj_str(args)) {
            pi_msg_add_tool_call(&acc->assistant_msg, id, name, args);
        } else {
            /* Wrap truncated/invalid tool-call arguments so sessions are never poisoned. */
            sb_puts(&safe_args, "{\"_invalid_args\":");
            json_write_escaped(&safe_args, args);
            sb_putc(&safe_args, '}');
            pi_msg_add_tool_call(&acc->assistant_msg, id, name, safe_args.data);
        }
        sb_free(&safe_args);
        if (acc->tools[i].thought_sig && acc->assistant_msg.block_count > 0) {
            PiContentBlock *blk = &acc->assistant_msg.blocks[acc->assistant_msg.block_count - 1];
            free(blk->thought_sig);
            blk->thought_sig = pi_strdup(acc->tools[i].thought_sig);
        }
    }
    if (model) {
        acc->usage.cost_usd = pi_calculate_usage_cost(model, &acc->usage);
    }
    if (!acc->done_called && acc->cbs.on_done) {
        acc->done_called = true;
        acc->cbs.on_done(&acc->usage, acc->stop_reason ? acc->stop_reason : "stop", acc->cbs.userdata);
    }
}

static void sse_bridge(const char *event, const char *data, void *userdata) {
    PiStreamAccumulator *acc = (PiStreamAccumulator *)userdata;
    pi_stream_acc_feed_sse(acc, event, data);
}

/* Retry delay for transient failures. `attempt` is 0-based. If `retry_after_hdr`
 * holds a positive integer (seconds) it is honored verbatim, clamped to 1..30s.
 * Otherwise: exponential 500/1500/3500ms (capped) plus up to 50% jitter derived
 * from `jitter_seed`, so many parallel workers never retry in lockstep. Pure. */
int pi_compute_retry_delay_ms(int attempt, const char *retry_after_hdr, uint32_t jitter_seed);
int pi_compute_retry_delay_ms(int attempt, const char *retry_after_hdr, uint32_t jitter_seed) {
    if (retry_after_hdr) {
        const char *p = retry_after_hdr;
        while (*p == ' ' || *p == '\t') p++;
        if (*p >= '0' && *p <= '9') {
            long secs = 0;
            while (*p >= '0' && *p <= '9') {
                secs = secs * 10 + (*p - '0');
                if (secs > 100000) secs = 100000;
                p++;
            }
            if (secs < 1) secs = 1;
            if (secs > 30) secs = 30;
            return (int)(secs * 1000);
        }
    }
    static const int base_ms[3] = { 500, 1500, 3500 };
    int idx = attempt < 0 ? 0 : (attempt > 2 ? 2 : attempt);
    int base = base_ms[idx];
    uint32_t h = jitter_seed ^ (0x9E3779B9u * (uint32_t)(attempt + 1));
    h ^= h >> 16; h *= 0x85EBCA6Bu; h ^= h >> 13; h *= 0xC2B2AE35u; h ^= h >> 16;
    return base + (int)(h % (uint32_t)(base / 2 + 1));
}

/* Best-effort scan of an error body/header dump for a Retry-After value
 * ("Retry-After: 5", "retry_after": 5, "retry after 5"). Copies the digits
 * into out (NUL-terminated); returns false when nothing usable is found. */
static bool pi_find_retry_after(const char *text, char *out, size_t out_sz) {
    if (!text || !out || out_sz < 2) return false;
    for (const char *p = text; *p; p++) {
        if (tolower((unsigned char)*p) != 'r' || strncasecmp(p, "retry", 5) != 0) continue;
        const char *q = p + 5;
        if (*q != '-' && *q != '_' && *q != ' ') continue;
        q++;
        if (strncasecmp(q, "after", 5) != 0) continue;
        q += 5;
        while (*q == ' ' || *q == ':' || *q == '=' || *q == '"' || *q == '\t') q++;
        size_t n = 0;
        while (q[n] >= '0' && q[n] <= '9' && n + 1 < out_sz) { out[n] = q[n]; n++; }
        if (n > 0) { out[n] = '\0'; return true; }
    }
    return false;
}

bool pi_provider_stream(
    const PiModelInfo *model,
    const char *api_key,
    const char *base_url,
    const char *system_prompt,
    const PiMessage *messages,
    size_t msg_count,
    const PiToolDef *tools,
    size_t tool_count,
    PiThinkingLevel thinking,
    const PiStreamCallbacks *cbs,
    PiMessage *assistant_out,
    PiUsage *usage_out,
    char **stop_reason_out,
    volatile sig_atomic_t *abort_flag,
    StrBuf *err_buf
) {
    if (assistant_out) memset(assistant_out, 0, sizeof(*assistant_out));
    if (usage_out) memset(usage_out, 0, sizeof(*usage_out));
    if (stop_reason_out) *stop_reason_out = NULL;
    if (!model) {
        if (err_buf) sb_puts(err_buf, "no model selected");
        return false;
    }
    if (model->wire == PI_WIRE_ACP) {
        if (err_buf) sb_puts(err_buf, "ACP provider must run through pi_agent_prompt (ACP transport)");
        return false;
    }

    PiCredential cred;
    bool have_cred = pi_auth_get_credential(model->provider, api_key, &cred);
    if (have_cred && cred.type == PI_CRED_OAUTH) {
        StrBuf ref_err; sb_init(&ref_err);
        if (!pi_oauth_ensure_fresh(model->provider, &cred, &ref_err)) {
            if (err_buf) sb_printf(err_buf, "OAuth token refresh failed: %s", ref_err.data ? ref_err.data : "");
            sb_free(&ref_err);
            pi_cred_free(&cred);
            return false;
        }
        sb_free(&ref_err);
    }
    const char *eff_key = (have_cred && cred.token && cred.token[0]) ? cred.token : api_key;
    char *custom_key = NULL;
    if (!eff_key || !eff_key[0]) {
        custom_key = resolve_custom_provider_api_key(model->provider);
        if (custom_key && custom_key[0]) eff_key = custom_key;
    }
    char *vertex_adc_tok = NULL;
    bool vertex_from_adc = false;
    if (strcmp(model->provider, "google-vertex") == 0 && (!eff_key || !eff_key[0])) {
        StrBuf adc_err; sb_init(&adc_err);
        vertex_adc_tok = pi_vertex_fetch_access_token(&adc_err);
        if (!vertex_adc_tok || !vertex_adc_tok[0]) {
            if (err_buf) sb_printf(err_buf, "Vertex AI ADC token failed: %s — run: pi auth login google-vertex", adc_err.data && adc_err.len ? adc_err.data : "not signed in");
            sb_free(&adc_err);
            free(vertex_adc_tok);
            free(custom_key);
            pi_cred_free(&cred);
            return false;
        }
        sb_free(&adc_err);
        eff_key = vertex_adc_tok;
        vertex_from_adc = true;
    }
    bool vertex_express = (strcmp(model->provider, "google-vertex") == 0) &&
                          !vertex_from_adc && eff_key && eff_key[0] && !pi_starts_with(eff_key, "ya29.");

    if (model->wire != PI_WIRE_OPENAI && (!eff_key || !eff_key[0])) {
        if (err_buf) sb_printf(err_buf, "missing credentials for '%s' (run /login)", model->provider);
        free(custom_key);
        pi_cred_free(&cred);
        return false;
    }

    char *copilot_url = NULL;
    const char *eff_base = base_url;
    if (strcmp(model->provider, "openai-codex") == 0 && !getenv("PI_BASE_URL")) {
        eff_base = (cred.type == PI_CRED_OAUTH) ? "https://chatgpt.com/backend-api" : "https://api.openai.com/v1";
    }
    if (strcmp(model->provider, "github-copilot") == 0 && eff_key) {
        copilot_url = pi_oauth_extract_copilot_base_url(eff_key);
        if (copilot_url) eff_base = copilot_url;
    }

    if (pi_settings_is_offline()) {
        bool is_local = eff_base && (pi_starts_with(eff_base, "http://127.0.0.1") ||
                                     pi_starts_with(eff_base, "http://localhost") ||
                                     pi_starts_with(eff_base, "http://[::1]"));
        if (!is_local) {
            if (err_buf) sb_printf(err_buf, "offline mode enabled (--offline / PI_OFFLINE); refusing request to '%s'", eff_base ? eff_base : model->provider);
            free(copilot_url);
            free(vertex_adc_tok);
            free(custom_key);
            pi_cred_free(&cred);
            return false;
        }
    }

    const CustomProviderMeta *custom_meta = find_custom_provider(model->provider);

    StrBuf url;
    sb_init(&url);
    StrBuf auth_hdr;
    sb_init(&auth_hdr);
    StrBuf extra_hdr;
    sb_init(&extra_hdr);
    const char *headers[32];
    int hi = 0;
    headers[hi++] = "Content-Type: application/json";

    if (vertex_express && !getenv("PI_BASE_URL") && !noosfera_vault_active_for(model->provider)) {
        sb_printf(&url, "https://aiplatform.googleapis.com/v1/publishers/google/models/%s:streamGenerateContent?alt=sse", model->id);
    } else {
        pi_provider_build_endpoint(model, eff_base, &url);
    }

    if (model->wire == PI_WIRE_BEDROCK) {
        StrBuf body;
        sb_init(&body);
        pi_build_request_json(model, system_prompt, messages, msg_count, tools, tool_count, thinking, &body);

        const char *bearer = getenv("AWS_BEARER_TOKEN_BEDROCK");
        const char *ak = getenv("AWS_ACCESS_KEY_ID");
        const char *sk = getenv("AWS_SECRET_ACCESS_KEY");
        const char *st_tok = getenv("AWS_SESSION_TOKEN");
        const char *region = getenv("AWS_REGION");
        if (!region || !region[0]) region = getenv("AWS_DEFAULT_REGION");
        if (!region || !region[0]) region = "us-east-1";

        StrBuf h_date, h_sha, h_stok;
        sb_init(&h_date); sb_init(&h_sha); sb_init(&h_stok);
        if (bearer && bearer[0]) {
            sb_printf(&auth_hdr, "Authorization: Bearer %s", bearer);
            headers[hi++] = auth_hdr.data;
        } else if (ak && ak[0] && sk && sk[0]) {
            /* Extract host & URI path from url */
            const char *hp = strstr(url.data, "://");
            hp = hp ? hp + 3 : url.data;
            const char *slash = strchr(hp, '/');
            char *host = slash ? pi_strndup(hp, (size_t)(slash - hp)) : pi_strdup(hp);
            const char *uri = slash ? slash : "/";
            PiSigV4Input si = {
                .method = "POST",
                .host = host,
                .canonical_uri = uri,
                .canonical_query = "",
                .service = "bedrock",
                .region = region,
                .access_key = ak,
                .secret_key = sk,
                .session_token = st_tok,
                .amz_date = NULL,
                .content_type = "application/json",
                .payload = body.data,
                .payload_len = body.len
            };
            PiSigV4Output so;
            if (!pi_sigv4_sign(&si, &so)) {
                free(host);
                sb_free(&h_date); sb_free(&h_sha); sb_free(&h_stok);
                sb_free(&body); sb_free(&url); sb_free(&auth_hdr); sb_free(&extra_hdr);
                free(copilot_url); free(custom_key); pi_cred_free(&cred);
                if (err_buf) sb_puts(err_buf, "AWS SigV4 signing failed");
                return false;
            }
            free(host);
            sb_printf(&h_date, "X-Amz-Date: %s", so.amz_date);
            sb_printf(&h_sha, "X-Amz-Content-Sha256: %s", so.payload_sha256);
            sb_printf(&auth_hdr, "Authorization: %s", so.authorization);
            headers[hi++] = h_date.data;
            headers[hi++] = h_sha.data;
            headers[hi++] = auth_hdr.data;
            if (st_tok && st_tok[0]) {
                sb_printf(&h_stok, "X-Amz-Security-Token: %s", st_tok);
                headers[hi++] = h_stok.data;
            }
        } else if (eff_key && eff_key[0]) {
            sb_printf(&auth_hdr, "Authorization: Bearer %s", eff_key);
            headers[hi++] = auth_hdr.data;
        }
        if (custom_meta && custom_meta->header_count > 0) {
            for (size_t ch = 0; ch < custom_meta->header_count && hi < 31; ch++) {
                if (custom_meta->headers[ch] && custom_meta->headers[ch][0]) {
                    headers[hi++] = custom_meta->headers[ch];
                }
            }
        }
        if (cbs && cbs->extra_headers && cbs->extra_header_count > 0) {
            for (size_t eh = 0; eh < cbs->extra_header_count && eh < 16 && hi < 31; eh++) {
                if (cbs->extra_headers[eh] && cbs->extra_headers[eh][0]) {
                    headers[hi++] = cbs->extra_headers[eh];
                }
            }
        }
        headers[hi] = NULL;

        StrBuf resp_buf; sb_init(&resp_buf);
        int status = 0;
        bool bok = http_post_json(url.data, headers, body.data, &resp_buf, abort_flag, &status, err_buf);
        if (bok) {
            PiMessage bmsg; memset(&bmsg, 0, sizeof(bmsg));
            PiUsage busage; memset(&busage, 0, sizeof(busage));
            char *bstop = NULL;
            bok = pi_bedrock_parse_response(resp_buf.data, model, &bmsg, &busage, &bstop, err_buf);
            if (bok) {
                pi_provider_record_health(model->provider, 200, NULL);
                if (cbs && cbs->on_text_delta) {
                    for (size_t i = 0; i < bmsg.block_count; i++) {
                        if (bmsg.blocks[i].type == PI_BLOCK_TEXT && bmsg.blocks[i].text) {
                            cbs->on_text_delta(bmsg.blocks[i].text, cbs->userdata);
                        }
                    }
                }
                if (cbs && cbs->on_done) cbs->on_done(&busage, bstop ? bstop : "stop", cbs->userdata);
                if (assistant_out) *assistant_out = bmsg;
                else pi_msg_free(&bmsg);
                if (usage_out) *usage_out = busage;
                if (stop_reason_out) *stop_reason_out = bstop;
                else free(bstop);
            } else {
                pi_msg_free(&bmsg);
                free(bstop);
            }
        } else if (status > 0) {
            pi_provider_record_health(model->provider, status, NULL);
        }
        sb_free(&resp_buf);
        sb_free(&h_date); sb_free(&h_sha); sb_free(&h_stok);
        sb_free(&body); sb_free(&url); sb_free(&auth_hdr); sb_free(&extra_hdr);
        free(copilot_url); free(custom_key); pi_cred_free(&cred);
        return bok;
    }

    if (model->wire == PI_WIRE_ANTHROPIC) {
        bool is_oauth = (cred.type == PI_CRED_OAUTH) || (eff_key && pi_starts_with(eff_key, "sk-ant-oat"));
        if (is_oauth) {
            sb_printf(&auth_hdr, "Authorization: Bearer %s", eff_key);
            headers[hi++] = auth_hdr.data;
            headers[hi++] = "anthropic-version: 2023-06-01";
            headers[hi++] = "anthropic-beta: oauth-2025-04-20";
        } else {
            sb_printf(&auth_hdr, "x-api-key: %s", eff_key);
            headers[hi++] = auth_hdr.data;
            headers[hi++] = "anthropic-version: 2023-06-01";
        }
    } else if (model->wire == PI_WIRE_GOOGLE) {
        if (vertex_express) {
            sb_printf(&auth_hdr, "x-goog-api-key: %s", eff_key);
        } else if (cred.type == PI_CRED_OAUTH || strcmp(model->provider, "google-vertex") == 0) {
            sb_printf(&auth_hdr, "Authorization: Bearer %s", eff_key);
        } else {
            sb_printf(&auth_hdr, "x-goog-api-key: %s", eff_key);
        }
        headers[hi++] = auth_hdr.data;
        if (strcmp(model->provider, "google-vertex") == 0 && !vertex_express) {
            char *vp = pi_vertex_resolve_project();
            if (vp && vp[0]) {
                sb_printf(&extra_hdr, "x-goog-user-project: %s", vp);
                headers[hi++] = extra_hdr.data;
            }
            free(vp);
        }
    } else {
        if (strcmp(model->provider, "azure-openai") == 0 && eff_key && eff_key[0]) {
            sb_printf(&auth_hdr, "api-key: %s", eff_key);
            headers[hi++] = auth_hdr.data;
        } else if (eff_key && eff_key[0] &&
                   !(strcmp(model->provider, "ollama") == 0 && strcmp(eff_key, "local") == 0)) {
            sb_printf(&auth_hdr, "Authorization: Bearer %s", eff_key);
            headers[hi++] = auth_hdr.data;
        }
        if (strcmp(model->provider, "github-copilot") == 0) {
            headers[hi++] = "User-Agent: GitHubCopilotChat/0.35.0";
            headers[hi++] = "Editor-Version: vscode/1.107.0";
            headers[hi++] = "Editor-Plugin-Version: copilot-chat/0.35.0";
            headers[hi++] = "Copilot-Integration-Id: vscode-chat";
        }
        if (strcmp(model->provider, "openai-codex") == 0 && cred.account_id && cred.account_id[0]) {
            sb_printf(&extra_hdr, "chatgpt-account-id: %s", cred.account_id);
            headers[hi++] = extra_hdr.data;
        }
    }
    if (strcmp(model->provider, "opencode") == 0 || strcmp(model->provider, "opencode-go") == 0) {
        headers[hi++] = "x-opencode-session: pi-c";
    }
    if (custom_meta && custom_meta->header_count > 0) {
        for (size_t ch = 0; ch < custom_meta->header_count && hi < 31; ch++) {
            if (custom_meta->headers[ch] && custom_meta->headers[ch][0]) {
                headers[hi++] = custom_meta->headers[ch];
            }
        }
    }
    if (cbs && cbs->extra_headers && cbs->extra_header_count > 0) {
        for (size_t eh = 0; eh < cbs->extra_header_count && eh < 16 && hi < 31; eh++) {
            if (cbs->extra_headers[eh] && cbs->extra_headers[eh][0]) {
                headers[hi++] = cbs->extra_headers[eh];
            }
        }
    }
    headers[hi] = NULL;

    StrBuf body;
    sb_init(&body);
    pi_build_request_json(model, system_prompt, messages, msg_count, tools, tool_count, thinking, &body);

    /* Auto-retry transient failures (429/5xx/529/network) before any tokens stream. */
    const int max_retries = 3;

    PiStreamAccumulator acc;
    memset(&acc, 0, sizeof(acc));
    bool ok = false;
    bool vertex_401_retried = false;

    for (int attempt = 0; attempt <= max_retries; attempt++) {
        pi_stream_acc_init(&acc, model->wire, cbs);
        StrBuf attempt_err;
        sb_init(&attempt_err);
        int status = 0;
        ok = http_post_sse(url.data, headers, body.data, sse_bridge, &acc, abort_flag, &status, &attempt_err);
        if (ok && acc.err_msg[0]) {
            ok = false;
            sb_puts(&attempt_err, acc.err_msg);
        }

        bool streamed_any = (acc.text_buf.len > 0 || acc.think_buf.len > 0 || acc.tool_count > 0);
        bool aborted = (abort_flag && *abort_flag);
        if (!ok && !aborted && !streamed_any && status == 401 &&
            vertex_from_adc && !vertex_401_retried) {
            vertex_401_retried = true;
            pi_vertex_clear_token_cache();
            StrBuf rerr; sb_init(&rerr);
            char *fresh = pi_vertex_fetch_access_token(&rerr);
            sb_free(&rerr);
            if (fresh && fresh[0]) {
                free(vertex_adc_tok);
                vertex_adc_tok = fresh;
                eff_key = vertex_adc_tok;
                sb_reset(&auth_hdr);
                sb_printf(&auth_hdr, "Authorization: Bearer %s", eff_key);
                for (int hj = 0; hj < hi; hj++) {
                    if (headers[hj] && strncmp(headers[hj], "Authorization:", 14) == 0) {
                        headers[hj] = auth_hdr.data;
                        break;
                    }
                }
                pi_stream_acc_free(&acc);
                sb_free(&attempt_err);
                attempt--;
                continue;
            }
            free(fresh);
        }
        bool retryable = (!ok && !aborted && !streamed_any &&
                          (status == 0 || status == 429 || status == 500 ||
                           status == 502 || status == 503 || status == 504 || status == 529));
        /* Fireworks occasionally 400s with "model_required" on a transient router glitch. */
        bool fw_model_required_retry = (!ok && !aborted && !streamed_any && status == 400 &&
                                        model->provider && strcmp(model->provider, "fireworks-ai") == 0 &&
                                        attempt_err.data && strstr(attempt_err.data, "model_required") != NULL);

        if ((retryable || fw_model_required_retry) &&
            attempt < (fw_model_required_retry ? 2 : max_retries)) {
            pi_stream_acc_free(&acc);
            struct timespec jts;
            clock_gettime(CLOCK_MONOTONIC, &jts);
            uint32_t jseed = (uint32_t)getpid() ^ (uint32_t)jts.tv_nsec ^ (uint32_t)jts.tv_sec;
            char ra_buf[16];
            bool have_ra = (status == 429 || status == 503) &&
                           pi_find_retry_after(attempt_err.data, ra_buf, sizeof(ra_buf));
            sb_free(&attempt_err);
            int wait_ms = pi_compute_retry_delay_ms(attempt, have_ra ? ra_buf : NULL, jseed);
            if (have_ra) wait_ms += (int)((jseed >> 7) % 1000u); /* de-sync identical Retry-After values */
            int waited = 0;
            while (waited < wait_ms) {
                if (abort_flag && *abort_flag) {
                    if (err_buf) sb_puts(err_buf, "request aborted");
                    pi_stream_acc_init(&acc, model->wire, cbs);
                    goto stream_done;
                }
                int step = (wait_ms - waited < 50) ? (wait_ms - waited) : 50;
                poll(NULL, 0, step);
                pi_fire_poll_tick();
                waited += step;
            }
            continue;
        }

        if (!ok && err_buf && attempt_err.len > 0) sb_puts(err_buf, attempt_err.data);
        if (ok) {
            pi_provider_record_health(model->provider, 200, NULL);
        } else if (status == 401 || status == 403 || status == 429 || status >= 500) {
            pi_provider_record_health(model->provider, status, status == 401 || status == 403 ? "HTTP authentication failed" : (status == 429 ? "rate limited" : "server error"));
        }
        sb_free(&attempt_err);
        break;
    }

stream_done:
    if (!ok) acc.done_called = true; /* suppress empty turn_end on HTTP/network error */
    pi_stream_acc_finalize(&acc, model);

    if (assistant_out) {
        *assistant_out = acc.assistant_msg;
        memset(&acc.assistant_msg, 0, sizeof(acc.assistant_msg));
    }
    if (usage_out) *usage_out = acc.usage;
    if (stop_reason_out) {
        *stop_reason_out = acc.stop_reason;
        acc.stop_reason = NULL;
    }

    pi_stream_acc_free(&acc);
    sb_free(&url);
    sb_free(&auth_hdr);
    sb_free(&extra_hdr);
    sb_free(&body);
    free(copilot_url);
    free(vertex_adc_tok);
    free(custom_key);
    pi_cred_free(&cred);
    return ok;
}

typedef struct PiProviderHealthEntry {
    char provider[64];
    char status[24];  /* "ok"|"auth_failed"|"rate_limited"|"degraded" */
    char reason[128];
    int last_http_status;
    int64_t updated_ms;
} PiProviderHealthEntry;

static PiProviderHealthEntry g_prov_health[32];
static size_t g_prov_health_count = 0;

void pi_provider_reset_health(void) {
    memset(g_prov_health, 0, sizeof(g_prov_health));
    g_prov_health_count = 0;
}

void pi_provider_record_health(const char *provider, int http_status, const char *reason) {
    if (!provider || !provider[0]) return;
    size_t idx = g_prov_health_count;
    for (size_t i = 0; i < g_prov_health_count; i++) {
        if (strcmp(g_prov_health[i].provider, provider) == 0) {
            idx = i;
            break;
        }
    }
    if (idx == g_prov_health_count) {
        if (g_prov_health_count < 32) {
            g_prov_health_count++;
        } else {
            idx = 0;
        }
    }
    PiProviderHealthEntry *e = &g_prov_health[idx];
    snprintf(e->provider, sizeof(e->provider), "%s", provider);
    e->last_http_status = http_status;
    e->updated_ms = pi_now_ms();
    if (http_status >= 200 && http_status < 300) {
        snprintf(e->status, sizeof(e->status), "ok");
        e->reason[0] = '\0';
    } else if (http_status == 401 || http_status == 403) {
        snprintf(e->status, sizeof(e->status), "auth_failed");
        snprintf(e->reason, sizeof(e->reason), "%s", (reason && reason[0]) ? reason : "HTTP authentication failed");
    } else if (http_status == 429) {
        snprintf(e->status, sizeof(e->status), "rate_limited");
        snprintf(e->reason, sizeof(e->reason), "%s", (reason && reason[0]) ? reason : "HTTP 429 rate limited");
    } else if (http_status >= 500) {
        snprintf(e->status, sizeof(e->status), "degraded");
        snprintf(e->reason, sizeof(e->reason), "%s", (reason && reason[0]) ? reason : "provider server error");
    } else {
        snprintf(e->status, sizeof(e->status), "unknown");
        snprintf(e->reason, sizeof(e->reason), "%s", (reason && reason[0]) ? reason : "");
    }
}

const char *pi_provider_health_status(const char *provider, char *reason_out, size_t reason_cap) {
    if (reason_out && reason_cap > 0) reason_out[0] = '\0';
    if (!provider || !provider[0]) return "unknown";
    for (size_t i = 0; i < g_prov_health_count; i++) {
        if (strcmp(g_prov_health[i].provider, provider) == 0) {
            if (reason_out && reason_cap > 0) {
                snprintf(reason_out, reason_cap, "%s", g_prov_health[i].reason);
            }
            return g_prov_health[i].status;
        }
    }
    return "unknown";
}
