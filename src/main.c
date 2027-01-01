#include "acp.h"
#include "pi_version.h"
#include "agent.h"
#include "context.h"
#include "modes.h"
#include "oauth.h"
#include "packages.h"
#include "provider.h"
#include "rebuild.h"
#include "session.h"
#include "settings.h"
#include "str.h"
#include "templates.h"
#include "theme.h"
#include "tui.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PI_C_VERSION PI_VERSION

static void print_usage(void) {
    puts(
        "pi-c " PI_C_VERSION " — Pi coding agent ported to C23 & compiled with FTLC\n\n"
        "Usage:\n"
        "  pi [options] [--] [@files...] [prompt...]\n"
        "  pi rebuild [--no-default-ext] [--with <file.c>]\n"
        "  pi update-models   (sync 600+ models from models.dev & rebuild)\n"
        "  pi install <source> [-l]  |  pi remove|uninstall <name> [-l]\n"
        "  pi list  |  pi update [name]  |  pi config [-l] [enable|disable|toggle <name>]\n"
        "  pi auth <status|list|check <provider>|print-api-key [--provider <p>]|print-bearer-token [--provider <p>]|login <provider> [--api-key]|logout <provider>>\n"
        "  pi mcp <list|add <name> [-l] (--url <url> | -- <cmd> [args])|remove <name> [-l]>\n"
        "  pi ext <list|new <name>|add <file.c>> [--global]\n\n"
        "Options:\n"
        "  -p, --print                     Run prompt once, print reply to stdout, exit\n"
        "      --mode <text|json|rpc|ag-ui> Select output/control interface\n"
        "      --ag-ui                     Stream structured AG-UI JSONL events\n"
        "      --tui-mode <fullscreen|regular>  Select fullscreen TUI or inline REPL\n"
        "      --start-mode <name>         default | plan | review | fast\n"
        "      --fast                      Fast agent invocation (skip MCP, ext, skills, templates, session; thinking=off)\n"
        "      --provider <name>           anthropic, openai, google, openrouter, ollama, ...\n"
        "      --model <pattern>           Model ID, alias, or provider/id:thinking\n"
        "      --models <patterns>         Comma-separated globs for Ctrl+P model cycling\n"
        "      --thinking <level>          off | minimal | low | medium | high | xhigh\n"
        "      --api-key <key>             Override API key for this run\n"
        "      --system-prompt <text|file> Replace base system prompt\n"
        "      --append-system-prompt <t>  Append text or file contents to system prompt\n"
        "  -t, --tools <list|patterns>     Allow tools (comma list, +name, -name, globs)\n"
        " -xt, --exclude-tools <list>      Exclude tools (comma list or globs)\n"
        " -nt, --no-tools                  Disable all tools\n"
        "-nbt, --no-builtin-tools          Disable built-in tools (keep ext/MCP tools)\n"
        "  -a, --approve                   Require confirmation before mutating tools\n"
        " -na, --no-approve                Disable confirmation prompts (default)\n"
        "      --goal <objective>          Set an active goal with goal_update/goal_complete\n"
        "      --max-turns <N>             Max agent turns per prompt (0=unlimited, 1..500, env PI_MAX_TURNS)\n"
        "      --max-cost <USD>            Hard cost brake (exit 3 when reached, env PI_MAX_COST)\n"
        "      --summary-only              Print compact summary only (full log in /tmp/pi_run_*.log)\n"
        "      --json-summary              Print single-line JSON summary (full log in /tmp/pi_run_*.log)\n"
        "      --offload <noosfera|none>   Offload heavy bash commands to Noosfera Cloud\n"
        "      --rollback-on-incomplete    Snapshot & rollback git tree on max_turns/max_cost\n"
        "      --metrics-out <path>        Export task metrics JSON (no secrets) on exit\n"
        "      --lean                      Minimal core (disables optional swarm/board/auto-offload)\n"
        "      --enable-ext <csv>          Explicitly enable compiled-in extensions (overrides --lean)\n"
        "      --disable-ext <csv>         Disable compiled-in extensions (comma-separated)\n"
        "  -e, --extension <file.js>       Load a plain JS extension in embedded QuickJS\n"
        " -ne, --no-extensions             Disable auto-discovered extensions\n"
        "      --skill <path>              Load an additional skill directory or SKILL.md\n"
        " -ns, --no-skills                 Disable auto-discovered skills\n"
        " -nc, --no-context-files          Skip loading AGENTS.md / CLAUDE.md / SYSTEM.md\n"
        "      --prompt-template <path>    Load an extra prompt template file or dir\n"
        " -np, --no-prompt-templates       Disable prompt templates\n"
        "      --theme <path>              Load a custom JSON theme file\n"
        "      --use-theme <name>          Select theme (dark|light|orbital|blood|<name>)\n"
        "      --no-themes                 Force default dark theme\n"
        "      --no-mcp                    Skip connecting configured MCP servers\n"
        "      --offline                   Block non-local HTTP requests & git operations\n"
        "      --verbose                   Print extra diagnostic details\n"
        "      --list-models [q]           List built-in models and exit\n"
        "  -c, --continue                  Continue most recent session for this dir\n"
        "  -r, --resume                    List saved sessions and exit\n"
        "      --session <file|id>         Load/append a session file or partial ID\n"
        "      --session-id <id>           Set explicit session ID for new session\n"
        "      --fork <file|id>            Load a session and immediately fork to a new file\n"
        "      --session-dir <dir>         Override session storage directory\n"
        "      --agent-dir <dir>           Override agent config directory (~/.pi/agent)\n"
        "  -n, --name <title>              Set display name for the session\n"
        "      --no-session                Disable session persistence\n"
        "      --export <in> [out]         Export JSONL session to HTML or Markdown (.md)\n"
        "  -v, --version                   Print version and exit\n"
        "  -h, --help                      Show this help\n"
    );
}

static char *read_piped_stdin(void) {
    if (isatty(STDIN_FILENO)) return NULL;
    StrBuf sb;
    sb_init(&sb);
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) {
        sb_putn(&sb, buf, n);
        if (sb.len > 512 * 1024) break;
    }
    if (sb.len == 0) { sb_free(&sb); return NULL; }
    return sb_take(&sb);
}

static int list_models_cmd(const char *filter) {
    size_t count = 0;
    const PiModelInfo *models = pi_provider_list_all(&count);
    for (size_t i = 0; i < count; i++) {
        if (filter && filter[0] &&
            !pi_icontains(models[i].id, filter) &&
            !pi_icontains(models[i].provider, filter) &&
            !(models[i].alias && pi_icontains(models[i].alias, filter))) {
            continue;
        }
        printf("%-14s %-30s alias=%-12s ctx=%-7d think=%s\n",
            models[i].provider,
            models[i].id,
            models[i].alias ? models[i].alias : "-",
            models[i].context_window,
            models[i].supports_thinking ? "yes" : "no");
    }
    return 0;
}

static void cli_oauth_status(const char *msg, void *ud) { (void)ud; printf("%s\n", msg); fflush(stdout); }
static void cli_oauth_url(const char *url, const char *code, void *ud) {
    (void)ud;
    if (url && url[0]) printf("\n  URL:  %s\n", url);
    if (code && code[0]) printf("  Code: %s\n\n", code);
    fflush(stdout);
}
static bool cli_oauth_manual(const char *prompt, char *out, size_t cap, void *ud) {
    (void)ud;
    printf("%s ", prompt ? prompt : "Input:");
    fflush(stdout);
    if (!fgets(out, (int)cap, stdin)) return false;
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r')) out[--l] = '\0';
    return out[0] != '\0';
}

static int run_auth_cmd(int argc, char **argv) {
    const char *sub = (argc >= 3) ? argv[2] : "status";
    if (strcmp(sub, "status") == 0 || strcmp(sub, "list") == 0) {
        size_t n = 0;
        const char *const *provs = pi_provider_names(&n);
        printf("Provider authentication (auth.json + env):\n");
        for (size_t i = 0; i < n; i++) {
            if (pi_acp_is_provider(provs[i])) {
                bool avail = pi_acp_cli_available(provs[i], NULL, 0);
                printf("  %-16s %s\n", provs[i], avail ? "official CLI (ACP)" : "not installed (official CLI)");
                continue;
            }
            PiAuthStatus st = pi_auth_status(provs[i], NULL);
            if (strcmp(provs[i], "google-vertex") == 0 && st == PI_AUTH_NONE && pi_vertex_adc_available()) {
                char *proj = pi_vertex_resolve_project();
                if (proj && proj[0]) printf("  %-16s gcloud ADC (project: %s)\n", provs[i], proj);
                else printf("  %-16s gcloud ADC\n", provs[i]);
                free(proj);
                continue;
            }
            if (st != PI_AUTH_NONE || pi_oauth_supports_provider(provs[i])) {
                printf("  %-16s %s%s\n", provs[i], pi_auth_status_label(st),
                    pi_oauth_supports_provider(provs[i]) ? " (supports OAuth)" : "");
            }
        }
        return 0;
    }
    if (strcmp(sub, "check") == 0) {
        if (argc < 4) { fprintf(stderr, "Usage: pi auth check <provider>\n"); return 1; }
        const char *cp = argv[3];
        if (strcmp(cp, "antigravity") == 0 || strcmp(cp, "agy") == 0) cp = "agy-acp";
        else if (strcmp(cp, "gemini-cli") == 0) cp = "gemini-acp";
        else if (strcmp(cp, "vertex") == 0) cp = "google-vertex";
        if (pi_acp_is_provider(cp)) {
            if (pi_acp_cli_available(cp, NULL, 0)) {
                printf("%s: configured (official CLI via ACP)\n", cp);
                return 0;
            }
            printf("%s: not installed\n", cp);
            return 1;
        }
        PiAuthStatus st = pi_auth_status(cp, NULL);
        if (st == PI_AUTH_NONE && strcmp(cp, "google-vertex") == 0 && pi_vertex_adc_available()) {
            char *proj = pi_vertex_resolve_project();
            if (proj && proj[0]) printf("%s: configured (gcloud ADC, project: %s)\n", cp, proj);
            else printf("%s: configured (gcloud ADC)\n", cp);
            free(proj);
            return 0;
        }
        if (st == PI_AUTH_NONE) {
            printf("%s: not configured\n", cp);
            return 1;
        }
        printf("%s: configured (%s)\n", cp, pi_auth_status_label(st));
        return 0;
    }
    if (strcmp(sub, "print-api-key") == 0) {
        const char *prov = NULL;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--provider") == 0 && i + 1 < argc) prov = argv[++i];
            else if (argv[i][0] != '-' && !prov) prov = argv[i];
        }
        if (!prov || !prov[0]) {
            PiSettings st;
            pi_settings_load(&st);
            prov = st.default_provider[0] ? st.default_provider : "anthropic";
        }
        if (strcmp(prov, "vertex") == 0) prov = "google-vertex";
        char *key = pi_get_api_key(prov, NULL);
        if (key && key[0]) {
            puts(key);
            free(key);
            return 0;
        }
        free(key);
        fprintf(stderr, "error: no API key configured for '%s'\n", prov);
        return 1;
    }
    if (strcmp(sub, "print-bearer-token") == 0) {
        const char *prov = NULL;
        for (int i = 3; i < argc; i++) {
            if (strcmp(argv[i], "--provider") == 0 && i + 1 < argc) prov = argv[++i];
            else if (argv[i][0] != '-' && !prov) prov = argv[i];
        }
        if (!prov || !prov[0]) {
            PiSettings st;
            pi_settings_load(&st);
            prov = st.default_provider[0] ? st.default_provider : "anthropic";
        }
        if (strcmp(prov, "vertex") == 0) prov = "google-vertex";
        PiCredential cred;
        if (pi_auth_get_credential(prov, NULL, &cred) && cred.token && cred.token[0]) {
            puts(cred.token);
            pi_cred_free(&cred);
            return 0;
        }
        pi_cred_free(&cred);
        if (strcmp(prov, "google-vertex") == 0) {
            StrBuf err; sb_init(&err);
            char *tok = pi_vertex_fetch_access_token(&err);
            if (tok && tok[0]) {
                puts(tok);
                free(tok);
                sb_free(&err);
                return 0;
            }
            fprintf(stderr, "error: %s\n", err.data && err.len ? err.data : "failed to fetch Vertex ADC token");
            free(tok);
            sb_free(&err);
            return 1;
        }
        fprintf(stderr, "error: no credential configured for '%s'\n", prov);
        return 1;
    }
    if (strcmp(sub, "logout") == 0) {
        if (argc < 4) { fprintf(stderr, "Usage: pi auth logout <provider>\n"); return 1; }
        bool ok = pi_auth_remove_key(argv[3]);
        printf(ok ? "Removed credentials for %s\n" : "Failed to update auth.json\n", argv[3]);
        return ok ? 0 : 1;
    }
    if (strcmp(sub, "login") == 0) {
        if (argc < 4) { fprintf(stderr, "Usage: pi auth login <provider> [--api-key]\n"); return 1; }
        const char *prov = argv[3];
        if (strcmp(prov, "antigravity") == 0 || strcmp(prov, "agy") == 0) prov = "agy-acp";
        else if (strcmp(prov, "gemini-cli") == 0) prov = "gemini-acp";
        else if (strcmp(prov, "vertex") == 0) prov = "google-vertex";
        if (pi_acp_is_provider(prov)) {
            return pi_acp_run_login(prov);
        }
        bool force_key = false;
        for (int i = 4; i < argc; i++) if (strcmp(argv[i], "--api-key") == 0) force_key = true;
        if (!force_key && strcmp(prov, "google-vertex") == 0) {
            return pi_vertex_run_login();
        }
        if (!force_key && pi_oauth_supports_provider(prov)) {
            PiOAuthCallbacks cbs = {
                .on_status = cli_oauth_status,
                .on_url = cli_oauth_url,
                .on_manual_input = cli_oauth_manual
            };
            StrBuf err; sb_init(&err);
            bool ok = pi_oauth_login(prov, &cbs, &err);
            if (ok) printf("Signed in to %s (saved to ~/.pi/agent/auth.json)\n", prov);
            else fprintf(stderr, "error: %s\n", err.data ? err.data : "login failed");
            sb_free(&err);
            return ok ? 0 : 1;
        }
        printf("Enter API key for %s: ", prov);
        fflush(stdout);
        char buf[512] = {0};
        if (!fgets(buf, sizeof(buf), stdin)) return 1;
        size_t l = strlen(buf);
        while (l > 0 && (buf[l - 1] == '\n' || buf[l - 1] == '\r')) buf[--l] = '\0';
        if (!buf[0]) { fprintf(stderr, "error: empty key\n"); return 1; }
        bool ok = pi_auth_set_key(prov, buf);
        printf(ok ? "Saved API key for %s to ~/.pi/agent/auth.json\n" : "Failed to save key\n", prov);
        return ok ? 0 : 1;
    }
    fprintf(stderr, "Usage: pi auth <status|login <provider> [--api-key]|logout <provider>>\n");
    return 1;
}

static void init_self_bin_env(const char *argv0) {
    if (!argv0 || !argv0[0]) return;
    char resolved[4096];
    if (strchr(argv0, '/')) {
        if (realpath(argv0, resolved)) {
            setenv("PI_SELF_BIN", resolved, 0);
        } else {
            setenv("PI_SELF_BIN", argv0, 0);
        }
        return;
    }
    const char *path_env = getenv("PATH");
    if (!path_env || !path_env[0]) {
        setenv("PI_SELF_BIN", argv0, 0);
        return;
    }
    char *copy = pi_strdup(path_env);
    char *p = copy;
    while (*p) {
        char *colon = strchr(p, ':');
        if (colon) *colon = '\0';
        const char *dir = p[0] ? p : ".";
        char *cand = pi_path_join(dir, argv0);
        if (cand && access(cand, X_OK) == 0) {
            if (realpath(cand, resolved)) {
                setenv("PI_SELF_BIN", resolved, 0);
            } else {
                setenv("PI_SELF_BIN", cand, 0);
            }
            free(cand);
            free(copy);
            return;
        }
        free(cand);
        if (!colon) break;
        p = colon + 1;
    }
    free(copy);
    setenv("PI_SELF_BIN", argv0, 0);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    const char *argv0 = argv[0];
    init_self_bin_env(argv0);
    setenv("PI_CODING_AGENT", "true", 0);
    char *cwd = pi_get_cwd();

    if (argc >= 2 && strcmp(argv[1], "auth") == 0) {
        int rc = run_auth_cmd(argc, argv);
        free(cwd);
        return rc;
    }

    if (argc >= 2 && strcmp(argv[1], "mcp") == 0) {
        int rc = pi_mcp_cli(argc, argv, cwd);
        free(cwd);
        return rc;
    }

    if (argc >= 2 && strcmp(argv[1], "config") == 0) {
        int rc = pi_packages_config_cli(argc, argv, cwd);
        free(cwd);
        return rc;
    }

    if (argc >= 2 && (strcmp(argv[1], "install") == 0 ||
                      strcmp(argv[1], "remove") == 0 ||
                      strcmp(argv[1], "uninstall") == 0 ||
                      strcmp(argv[1], "list") == 0 ||
                      (strcmp(argv[1], "update") == 0 && !(argc >= 3 && strcmp(argv[2], "--models") == 0)))) {
        int rc = pi_packages_cli(argc, argv, cwd);
        free(cwd);
        return rc;
    }

    /* Subcommand: update-models / update --models */
    if (argc >= 2 && (strcmp(argv[1], "update-models") == 0 ||
        (strcmp(argv[1], "update") == 0 && argc >= 3 && strcmp(argv[2], "--models") == 0))) {
        const char *env_src = getenv("PI_SRC_DIR");
        const char *src_dir = (env_src && env_src[0]) ? env_src : PI_SRC_DIR;
        StrBuf cmd;
        sb_init(&cmd);
        sb_printf(&cmd, "python3 \"%s/scripts/sync_models.py\" --output \"%s/src/models_catalog.inc\"", src_dir, src_dir);
        int sr = system(cmd.data);
        sb_free(&cmd);
        if (sr != 0) {
            fprintf(stderr, "error: failed to sync models from models.dev\n");
            free(cwd);
            return 1;
        }
        PiRebuildOptions ropts = {0};
        ropts.cwd = cwd;
        ropts.target_bin = argv0;
        StrBuf log;
        sb_init(&log);
        bool ok = pi_rebuild_self(&ropts, &log);
        fputs(log.data ? log.data : "", ok ? stdout : stderr);
        sb_free(&log);
        free(cwd);
        return ok ? 0 : 1;
    }

    /* Subcommands: rebuild, ext */
    if (argc >= 2 && strcmp(argv[1], "rebuild") == 0) {
        PiRebuildOptions ropts = {0};
        ropts.cwd = cwd;
        ropts.target_bin = argv0;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--no-default-ext") == 0) {
                ropts.no_default_ext = true;
            } else if (strcmp(argv[i], "--with") == 0 && i + 1 < argc && ropts.extra_count < 16) {
                ropts.extra_files[ropts.extra_count++] = argv[++i];
            } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
                ropts.target_bin = argv[++i];
            }
        }
        StrBuf log;
        sb_init(&log);
        bool ok = pi_rebuild_self(&ropts, &log);
        fputs(log.data ? log.data : "", ok ? stdout : stderr);
        sb_free(&log);
        free(cwd);
        return ok ? 0 : 1;
    }

    if (argc >= 2 && strcmp(argv[1], "ext") == 0) {
        const char *sub = (argc >= 3) ? argv[2] : "list";
        bool global = false;
        for (int i = 3; i < argc; i++) if (strcmp(argv[i], "--global") == 0) global = true;
        int rc = 0;
        if (strcmp(sub, "list") == 0) {
            PiExtRuntime rt;
            pi_ext_runtime_init(&rt, cwd, false);
            pi_ext_load_all(&rt);
            rc = pi_ext_cmd_list(&rt);
            pi_ext_runtime_free(&rt);
        } else if (strcmp(sub, "new") == 0) {
            const char *name = (argc >= 4 && argv[3][0] != '-') ? argv[3] : NULL;
            rc = pi_ext_cmd_new(cwd, name, global);
        } else if (strcmp(sub, "add") == 0) {
            const char *fp = (argc >= 4 && argv[3][0] != '-') ? argv[3] : NULL;
            rc = pi_ext_cmd_add(cwd, fp, global);
        } else {
            fprintf(stderr, "Usage: pi ext <list|new <name>|add <file.c>> [--global]\n");
            rc = 1;
        }
        free(cwd);
        return rc;
    }

    bool print_mode = false;
    const char *mode = "text";
    const char *tui_mode = "fullscreen";
    const char *start_mode = NULL;
    const char *provider_opt = NULL;
    const char *model_opt = NULL;
    const char *models_cycle_opt = NULL;
    const char *api_key_opt = NULL;
    const char *sys_prompt_opt = NULL;
    const char *append_sys_opts[16];
    size_t append_sys_count = 0;
    const char *tools_opt = NULL;
    const char *exclude_tools_opt = NULL;
    bool no_tools = false;
    bool no_builtin_tools = false;
    bool require_approve = false;
    bool approve_set = false;
    PiThinkingLevel thinking = PI_THINK_OFF;
    bool thinking_set = false;
    bool cont_session = false;
    bool resume_list = false;
    const char *session_file = NULL;
    const char *session_id_opt = NULL;
    const char *fork_opt = NULL;
    const char *session_dir_opt = NULL;
    const char *agent_dir_opt = NULL;
    const char *name_opt = NULL;
    bool no_session = false;
    bool no_mcp = false;
    bool no_skills = false;
    bool no_context_files = false;
    bool no_extensions = false;
    bool no_prompt_templates = false;
    bool no_themes = false;
    bool offline = false;
    bool fast_flag = false;
    bool verbose = false;
    bool summary_only = false;
    bool json_summary = false;
    bool ag_ui_mode = false;
    bool rollback_on_incomplete = false;
    const char *metrics_out = NULL;
    bool lean_mode = false;
    const char *enable_ext_opt = NULL;
    const char *disable_ext_opt = NULL;
    const char *offload_opt = NULL;
    double max_cost_opt = 0.0;
    const char *theme_path_opt = NULL;
    const char *use_theme_opt = NULL;
    const char *skill_opts[32];
    size_t skill_count = 0;
    const char *tpl_opts[32];
    size_t tpl_count = 0;
    const char *goal_opt = NULL;
    int max_turns_opt = 0;
    bool max_turns_set = false;
    const char *js_exts[32];
    size_t js_ext_count = 0;
    const char *export_in = NULL;
    const char *export_out = NULL;

    const char *at_files[64];
    size_t at_count = 0;
    StrBuf prompt_sb;
    sb_init(&prompt_sb);

    bool stop_opts = false;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!stop_opts && strcmp(a, "--") == 0) {
            stop_opts = true;
        } else if (!stop_opts && (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0)) {
            print_usage();
            sb_free(&prompt_sb); free(cwd);
            return 0;
        } else if (!stop_opts && (strcmp(a, "-v") == 0 || strcmp(a, "--version") == 0)) {
            printf("pi-c %s\n", PI_C_VERSION);
            sb_free(&prompt_sb); free(cwd);
            return 0;
        } else if (!stop_opts && strcmp(a, "--list-models") == 0) {
            const char *f = (i + 1 < argc && argv[i + 1][0] != '-') ? argv[++i] : NULL;
            int rc = list_models_cmd(f);
            sb_free(&prompt_sb); free(cwd);
            return rc;
        } else if (!stop_opts && (strcmp(a, "-p") == 0 || strcmp(a, "--print") == 0)) {
            print_mode = true;
        } else if (!stop_opts && strcmp(a, "--mode") == 0 && i + 1 < argc) {
            mode = argv[++i];
        } else if (!stop_opts && strcmp(a, "--tui-mode") == 0 && i + 1 < argc) {
            tui_mode = argv[++i];
        } else if (!stop_opts && strcmp(a, "--start-mode") == 0 && i + 1 < argc) {
            start_mode = argv[++i];
        } else if (!stop_opts && strcmp(a, "--provider") == 0 && i + 1 < argc) {
            provider_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--model") == 0 && i + 1 < argc) {
            model_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--models") == 0 && i + 1 < argc) {
            models_cycle_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--api-key") == 0 && i + 1 < argc) {
            api_key_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--system-prompt") == 0 && i + 1 < argc) {
            sys_prompt_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--append-system-prompt") == 0 && i + 1 < argc && append_sys_count < 16) {
            append_sys_opts[append_sys_count++] = argv[++i];
        } else if (!stop_opts && (strcmp(a, "-t") == 0 || strcmp(a, "--tools") == 0) && i + 1 < argc) {
            tools_opt = argv[++i];
        } else if (!stop_opts && (strcmp(a, "-xt") == 0 || strcmp(a, "--exclude-tools") == 0) && i + 1 < argc) {
            exclude_tools_opt = argv[++i];
        } else if (!stop_opts && (strcmp(a, "-nt") == 0 || strcmp(a, "--no-tools") == 0)) {
            no_tools = true;
        } else if (!stop_opts && (strcmp(a, "-nbt") == 0 || strcmp(a, "--no-builtin-tools") == 0)) {
            no_builtin_tools = true;
        } else if (!stop_opts && (strcmp(a, "-a") == 0 || strcmp(a, "--approve") == 0)) {
            require_approve = true; approve_set = true;
        } else if (!stop_opts && (strcmp(a, "-na") == 0 || strcmp(a, "--no-approve") == 0)) {
            require_approve = false; approve_set = true;
        } else if (!stop_opts && strcmp(a, "--thinking") == 0 && i + 1 < argc) {
            if (!pi_parse_thinking(argv[++i], &thinking)) {
                fprintf(stderr, "error: invalid --thinking level (off|minimal|low|medium|high|xhigh)\n");
                sb_free(&prompt_sb); free(cwd);
                return 1;
            }
            thinking_set = true;
        } else if (!stop_opts && (strcmp(a, "-c") == 0 || strcmp(a, "--continue") == 0)) {
            cont_session = true;
        } else if (!stop_opts && (strcmp(a, "-r") == 0 || strcmp(a, "--resume") == 0)) {
            resume_list = true;
        } else if (!stop_opts && strcmp(a, "--session") == 0 && i + 1 < argc) {
            session_file = argv[++i];
        } else if (!stop_opts && strcmp(a, "--session-id") == 0 && i + 1 < argc) {
            session_id_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--fork") == 0 && i + 1 < argc) {
            fork_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--session-dir") == 0 && i + 1 < argc) {
            session_dir_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--agent-dir") == 0 && i + 1 < argc) {
            agent_dir_opt = argv[++i];
        } else if (!stop_opts && (strcmp(a, "-n") == 0 || strcmp(a, "--name") == 0) && i + 1 < argc) {
            name_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--no-session") == 0) {
            no_session = true;
        } else if (!stop_opts && strcmp(a, "--no-mcp") == 0) {
            no_mcp = true;
        } else if (!stop_opts && strcmp(a, "--skill") == 0 && i + 1 < argc && skill_count < 32) {
            skill_opts[skill_count++] = argv[++i];
        } else if (!stop_opts && (strcmp(a, "-ns") == 0 || strcmp(a, "--no-skills") == 0)) {
            no_skills = true;
        } else if (!stop_opts && (strcmp(a, "-nc") == 0 || strcmp(a, "--no-context-files") == 0)) {
            no_context_files = true;
        } else if (!stop_opts && (strcmp(a, "-ne") == 0 || strcmp(a, "--no-extensions") == 0)) {
            no_extensions = true;
        } else if (!stop_opts && strcmp(a, "--prompt-template") == 0 && i + 1 < argc && tpl_count < 32) {
            tpl_opts[tpl_count++] = argv[++i];
        } else if (!stop_opts && (strcmp(a, "-np") == 0 || strcmp(a, "--no-prompt-templates") == 0)) {
            no_prompt_templates = true;
        } else if (!stop_opts && strcmp(a, "--theme") == 0 && i + 1 < argc) {
            theme_path_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--use-theme") == 0 && i + 1 < argc) {
            use_theme_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--no-themes") == 0) {
            no_themes = true;
        } else if (!stop_opts && strcmp(a, "--offline") == 0) {
            offline = true;
        } else if (!stop_opts && strcmp(a, "--fast") == 0) {
            fast_flag = true;
        } else if (!stop_opts && strcmp(a, "--verbose") == 0) {
            verbose = true;
        } else if (!stop_opts && strcmp(a, "--goal") == 0 && i + 1 < argc) {
            goal_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--max-turns") == 0 && i + 1 < argc) {
            max_turns_opt = atoi(argv[++i]);
            if (max_turns_opt < 0) max_turns_opt = 0;
            if (max_turns_opt > 500) max_turns_opt = 500;
            max_turns_set = true;
        } else if (!stop_opts && strcmp(a, "--max-cost") == 0 && i + 1 < argc) {
            max_cost_opt = atof(argv[++i]);
            if (max_cost_opt < 0.0) max_cost_opt = 0.0;
        } else if (!stop_opts && strcmp(a, "--summary-only") == 0) {
            summary_only = true;
            print_mode = true;
        } else if (!stop_opts && strcmp(a, "--json-summary") == 0) {
            json_summary = true;
            print_mode = true;
        } else if (!stop_opts && strcmp(a, "--ag-ui") == 0) {
            ag_ui_mode = true;
            print_mode = true;
        } else if (!stop_opts && strcmp(a, "--offload") == 0 && i + 1 < argc) {
            offload_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--rollback-on-incomplete") == 0) {
            rollback_on_incomplete = true;
        } else if (!stop_opts && strcmp(a, "--metrics-out") == 0 && i + 1 < argc) {
            metrics_out = argv[++i];
        } else if (!stop_opts && strcmp(a, "--lean") == 0) {
            lean_mode = true;
        } else if (!stop_opts && strcmp(a, "--enable-ext") == 0 && i + 1 < argc) {
            enable_ext_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--disable-ext") == 0 && i + 1 < argc) {
            disable_ext_opt = argv[++i];
        } else if (!stop_opts && (strcmp(a, "-e") == 0 || strcmp(a, "--extension") == 0) && i + 1 < argc && js_ext_count < 32) {
            js_exts[js_ext_count++] = argv[++i];
        } else if (!stop_opts && strcmp(a, "--export") == 0 && i + 1 < argc) {
            export_in = argv[++i];
            if (i + 1 < argc && argv[i + 1][0] != '-') export_out = argv[++i];
        } else if (a[0] == '@' && a[1] != '\0' && at_count < 64) {
            at_files[at_count++] = a + 1;
        } else {
            if (prompt_sb.len > 0) sb_putc(&prompt_sb, ' ');
            sb_puts(&prompt_sb, a);
        }
    }

    if (agent_dir_opt) pi_settings_set_agent_dir(agent_dir_opt);
    if (session_dir_opt) pi_settings_set_session_dir(session_dir_opt);
    if (offline) pi_settings_set_offline(true);
    if (fast_flag) {
        no_session = true;
        no_mcp = true;
        no_extensions = true;
        no_skills = true;
        no_prompt_templates = true;
        if (!thinking_set) thinking = PI_THINK_OFF;
        if (!start_mode && (!thinking_set || thinking == PI_THINK_OFF)) {
            start_mode = "fast";
        }
    }

    if (export_in) {
        char *out = export_out ? pi_strdup(export_out) : NULL;
        if (!out) {
            StrBuf ob; sb_init(&ob);
            sb_printf(&ob, "%s.html", export_in);
            out = sb_take(&ob);
        }
        char err[256];
        bool ok = (pi_ends_with(out, ".md") || pi_ends_with(out, ".markdown"))
            ? pi_session_export_md(export_in, out, err, sizeof(err))
            : pi_session_export_html(export_in, out, err, sizeof(err));
        if (ok) printf("Exported %s -> %s\n", export_in, out);
        else fprintf(stderr, "error: %s\n", err);
        free(out);
        sb_free(&prompt_sb);
        free(cwd);
        return ok ? 0 : 1;
    }

    if (resume_list) {
        size_t n = 0;
        char **list = pi_session_list(cwd, &n);
        if (n == 0) {
            printf("No saved sessions for %s\n", cwd);
        } else {
            PiSessionMeta *metas = calloc(n, sizeof(PiSessionMeta));
            if (metas) {
                for (size_t i = 0; i < n; i++) {
                    (void)pi_session_read_meta(list[i], &metas[i]);
                }
                /* Sort newest-first by mtime_sec */
                for (size_t i = 0; i < n; i++) {
                    for (size_t j = i + 1; j < n; j++) {
                        if (metas[j].mtime_sec > metas[i].mtime_sec) {
                            PiSessionMeta tmp = metas[i];
                            metas[i] = metas[j];
                            metas[j] = tmp;
                        }
                    }
                }
                time_t now = time(NULL);
                bool compact_tty = isatty(STDOUT_FILENO) && !verbose;
                for (size_t i = 0; i < n; i++) {
                    PiSessionMeta *meta = &metas[i];
                    const char *sid = (meta->session_id && meta->session_id[0]) ? meta->session_id : "-";
                    char short_id[12];
                    snprintf(short_id, sizeof(short_id), "%.8s", sid);
                    const char *nm = (meta->name && meta->name[0]) ? meta->name : "Untitled session";
                    char age[16];
                    long diff = (meta->mtime_sec > 0 && now > (time_t)meta->mtime_sec)
                        ? (long)(now - (time_t)meta->mtime_sec) : 0;
                    if (diff < 60) snprintf(age, sizeof(age), "now");
                    else if (diff < 3600) snprintf(age, sizeof(age), "%ldm ago", diff / 60);
                    else if (diff < 86400) snprintf(age, sizeof(age), "%ldh ago", diff / 3600);
                    else snprintf(age, sizeof(age), "%ldd ago", diff / 86400);
                    if (compact_tty) {
                        printf("%-9s %-7s (%3zu msgs)  %s\n", short_id, age, meta->msg_count, nm);
                    } else {
                        printf("%-9s %-7s (%3zu msgs)  %-52s  %s\n",
                            short_id, age, meta->msg_count, nm,
                            meta->path ? meta->path : "-");
                    }
                    pi_session_free_meta(meta);
                }
                free(metas);
            }
        }
        pi_session_free_list(list, n);
        sb_free(&prompt_sb);
        free(cwd);
        return 0;
    }

    PiSettings settings;
    pi_settings_load_for_cwd(&settings, cwd, approve_set && require_approve, approve_set && !require_approve);
    if (!provider_opt && settings.default_provider[0]) provider_opt = settings.default_provider;
    if (!model_opt && settings.default_model[0]) model_opt = settings.default_model;
    if (!thinking_set && settings.default_thinking[0]) {
        pi_parse_thinking(settings.default_thinking, &thinking);
    }

    PiModelInfo custom_model;
    char merr[256];
    const PiModelInfo *model = pi_resolve_model(provider_opt, model_opt, api_key_opt, &thinking, &custom_model, merr, sizeof(merr));
    if (!model) {
        fprintf(stderr, "error: %s\n", merr);
        sb_free(&prompt_sb);
        free(cwd);
        return 1;
    }

    PiTheme active_theme;
    const char *want_theme = use_theme_opt ? use_theme_opt : settings.theme;
    pi_theme_resolve(cwd, want_theme, theme_path_opt, no_themes, &active_theme);
    pi_theme_set_active(&active_theme);

    bool is_rpc = (strcmp(mode, "rpc") == 0);
    bool is_json = (strcmp(mode, "json") == 0);
    bool is_ag_ui = ag_ui_mode || (strcmp(mode, "ag-ui") == 0);
    bool interactive = !print_mode && !is_rpc && !is_json && !is_ag_ui && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);

    PiAgent ag;
    if (lean_mode || enable_ext_opt || disable_ext_opt) {
        pi_ext_configure_filter(lean_mode, enable_ext_opt, disable_ext_opt);
    }
    pi_agent_init(&ag, cwd, model, api_key_opt, thinking, !no_session, interactive);
    if (model == &custom_model) {
        ag.custom_model = custom_model;
        ag.model = &ag.custom_model;
    }
    ag.no_skills = no_skills;
    ag.no_context_files = no_context_files;
    ag.no_extensions = no_extensions;
    ag.verbose = verbose;
    if (approve_set) ag.require_approve = require_approve;

    if (sys_prompt_opt && sys_prompt_opt[0]) {
        char *full = pi_path_resolve(cwd, sys_prompt_opt);
        if (pi_file_exists(full) && !pi_is_dir(full)) {
            ag.system_prompt_override = pi_read_file(full, NULL);
        } else {
            ag.system_prompt_override = pi_strdup(sys_prompt_opt);
        }
        free(full);
    }
    for (size_t i = 0; i < append_sys_count; i++) {
        char *full = pi_path_resolve(cwd, append_sys_opts[i]);
        if (pi_file_exists(full) && !pi_is_dir(full)) {
            char *txt = pi_read_file(full, NULL);
            if (txt) { pi_agent_add_append_prompt(&ag, txt); free(txt); }
        } else {
            pi_agent_add_append_prompt(&ag, append_sys_opts[i]);
        }
        free(full);
    }
    for (size_t i = 0; i < skill_count; i++) pi_agent_add_extra_skill(&ag, skill_opts[i]);
    pi_agent_configure_tools(&ag, tools_opt, exclude_tools_opt, no_tools, no_builtin_tools);
    if (models_cycle_opt) pi_agent_set_model_cycle(&ag, models_cycle_opt);
    if (start_mode && !pi_agent_set_mode(&ag, start_mode)) {
        fprintf(stderr, "error: invalid --start-mode '%s' (default|plan|review|fast)\n", start_mode);
        pi_agent_free(&ag);
        sb_free(&prompt_sb);
        free(cwd);
        return 1;
    }
    if (!max_turns_set) {
        const char *env_mt = getenv("PI_MAX_TURNS");
        if (env_mt && env_mt[0]) {
            max_turns_opt = atoi(env_mt);
            if (max_turns_opt < 0) max_turns_opt = 0;
            if (max_turns_opt > 500) max_turns_opt = 500;
            max_turns_set = true;
        }
    }
    if (max_turns_set) ag.max_turns = max_turns_opt;
    else if (!interactive && goal_opt && goal_opt[0]) ag.max_turns = 128;
    if (max_cost_opt > 0.0) ag.max_cost_usd = max_cost_opt;
    if (rollback_on_incomplete) ag.rollback_on_incomplete = true;
    if (offload_opt) {
        if (strcmp(offload_opt, "none") == 0) ag.offload_mode[0] = '\0';
        else snprintf(ag.offload_mode, sizeof(ag.offload_mode), "%s", offload_opt);
    } else if (!ag.offload_mode[0] && settings.offload[0] && strcmp(settings.offload, "none") != 0) {
        snprintf(ag.offload_mode, sizeof(ag.offload_mode), "%s", settings.offload);
    }
    if (goal_opt && goal_opt[0]) {
        pi_goal_start(&ag.goal, goal_opt);
    }
    if ((sys_prompt_opt && sys_prompt_opt[0]) || append_sys_count > 0 || skill_count > 0 ||
        no_skills || no_context_files || start_mode || (goal_opt && goal_opt[0])) {
        pi_agent_refresh_system(&ag);
    }
    pi_agent_load_js_ext(&ag, js_exts, js_ext_count);
    pi_agent_load_templates(&ag, tpl_opts, tpl_count, no_prompt_templates);
    pi_agent_load_mcp(&ag, no_mcp);

    if (verbose) {
        ag.verbose = true;
        size_t tcnt = 0;
        PiToolDef *td = pi_agent_build_tools(&ag, &tcnt);
        fprintf(stderr, "[pi-c] model=%s/%s thinking=%s mode=%s theme=%s tools=%zu templates=%zu js_ext=%zu mcp=%zu\n",
            ag.model->provider, ag.model->id, pi_thinking_name(ag.thinking),
            ag.mode_name, active_theme.name, tcnt, ag.templates.count, ag.js_ext.loaded_files, ag.mcp.tool_count);
        pi_tools_free_defs(td);
    }

    if (fork_opt) {
        char *resolved = pi_session_resolve_path(cwd, fork_opt);
        if (!resolved || !pi_session_load(&ag.session, resolved)) {
            fprintf(stderr, "error: session not found: %s\n", fork_opt);
            free(resolved);
            pi_agent_free(&ag);
            sb_free(&prompt_sb);
            free(cwd);
            return 1;
        }
        free(resolved);
        char ferr[128];
        if (!pi_session_fork(&ag.session, ag.model->id, ferr, sizeof(ferr))) {
            fprintf(stderr, "error: %s\n", ferr);
            pi_agent_free(&ag);
            sb_free(&prompt_sb);
            free(cwd);
            return 1;
        }
    } else if (session_file) {
        char *resolved = pi_session_resolve_path(cwd, session_file);
        if (!resolved || !pi_session_load(&ag.session, resolved)) {
            fprintf(stderr, "error: session not found: %s\n", session_file);
            free(resolved);
            pi_agent_free(&ag);
            sb_free(&prompt_sb);
            free(cwd);
            return 1;
        }
        free(resolved);
    } else if (cont_session) {
        char *latest = pi_session_find_latest(cwd);
        if (latest) {
            pi_session_load(&ag.session, latest);
            free(latest);
        }
    }
    if (fork_opt || session_file || cont_session) {
        StrBuf wwarn; sb_init(&wwarn);
        (void)pi_agent_apply_session_workspace(&ag, &wwarn);
        if (wwarn.len > 0) fprintf(stderr, "%s\n", wwarn.data);
        sb_free(&wwarn);
    }
    if (session_id_opt && session_id_opt[0]) {
        free(ag.session.session_id);
        ag.session.session_id = pi_strdup(session_id_opt);
    }
    if (name_opt && name_opt[0]) {
        pi_session_set_name(&ag.session, name_opt);
    }

    int rc = 0;
    if (is_rpc) {
        rc = pi_run_rpc(&ag);
    } else {
        char *piped = (!interactive) ? read_piped_stdin() : NULL;
        StrBuf combined;
        sb_init(&combined);
        if (piped) {
            sb_puts(&combined, piped);
            if (prompt_sb.len > 0) sb_puts(&combined, "\n\n");
            free(piped);
        }
        if (prompt_sb.len > 0) sb_puts(&combined, prompt_sb.data);

        /* Expand leading /<template> [args] if it matches a loaded prompt template */
        if (combined.len > 1 && combined.data[0] == '/') {
            char *sp = strchr(combined.data + 1, ' ');
            char *tname = sp ? pi_strndup(combined.data + 1, (size_t)(sp - (combined.data + 1))) : pi_strdup(combined.data + 1);
            const char *targs = sp ? sp + 1 : "";
            const PiPromptTemplate *tpl = pi_templates_find(&ag.templates, tname);
            free(tname);
            if (tpl) {
                char *texp = pi_templates_expand(tpl, targs);
                sb_reset(&combined);
                sb_puts(&combined, texp);
                free(texp);
            }
        }

        char *expanded = (combined.len > 0 || at_count > 0)
            ? pi_context_expand_at_files(cwd, combined.data ? combined.data : "", at_files, at_count)
            : NULL;
        sb_free(&combined);

        if (is_ag_ui) {
            if (!expanded || !expanded[0]) {
                fprintf(stderr, "error: --ag-ui/--mode ag-ui requires a prompt\n");
                rc = 1;
            } else {
                rc = pi_run_ag_ui(&ag, expanded);
            }
        } else if (is_json) {
            if (!expanded || !expanded[0]) {
                fprintf(stderr, "error: --mode json requires a prompt\n");
                rc = 1;
            } else {
                rc = pi_run_json(&ag, expanded);
            }
        } else if (summary_only || json_summary) {
            if (!expanded || !expanded[0]) {
                fprintf(stderr, "error: --summary-only/--json-summary requires a prompt\n");
                rc = 1;
            } else {
                rc = pi_run_summary(&ag, expanded, json_summary);
            }
        } else if (print_mode || !interactive) {
            if (!expanded || !expanded[0]) {
                fprintf(stderr, "error: no prompt provided (run interactively in a terminal or pass a prompt)\n");
                rc = 1;
            } else {
                rc = pi_run_print(&ag, expanded);
            }
        } else if (strcmp(tui_mode, "regular") == 0) {
            rc = pi_run_regular_repl(&ag, expanded);
        } else {
            rc = pi_run_tui(&ag, expanded, argv0);
        }
        free(expanded);
    }

    if (metrics_out && metrics_out[0]) {
        if (!pi_agent_export_metrics(&ag, metrics_out)) {
            fprintf(stderr, "warning: failed to export metrics to %s\n", metrics_out);
        }
    }

    pi_agent_free(&ag);
    sb_free(&prompt_sb);
    free(cwd);
    return rc;
}
