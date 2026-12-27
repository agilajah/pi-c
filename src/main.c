#include "agent.h"
#include "context.h"
#include "modes.h"
#include "oauth.h"
#include "provider.h"
#include "rebuild.h"
#include "session.h"
#include "settings.h"
#include "str.h"
#include "tui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PI_C_VERSION "0.1.0"

static void print_usage(void) {
    puts(
        "pi-c " PI_C_VERSION " — Pi coding agent ported to C23 & compiled with FTLC\n\n"
        "Usage:\n"
        "  pi [options] [--] [@files...] [prompt...]\n"
        "  pi rebuild [--no-default-ext] [--with <file.c>]\n"
        "  pi update-models   (sync 600+ models from models.dev & rebuild)\n"
        "  pi auth <status|login <provider> [--api-key]|logout <provider>>\n"
        "  pi mcp <list|add <name> [-l] (--url <url> | -- <cmd> [args])|remove <name> [-l]>\n"
        "  pi ext <list|new <name>|add <file.c>> [--global]\n\n"
        "Options:\n"
        "  -p, --print              Run prompt once, print reply to stdout, exit\n"
        "      --mode <text|json|rpc>  Select output/control interface\n"
        "      --provider <name>    anthropic, openai, google, openrouter, ollama, openai-compat\n"
        "      --model <pattern>    Model ID, alias (sonnet, gpt4o, gemini-flash), or provider/id:thinking\n"
        "      --thinking <level>   off | low | medium | high\n"
        "      --api-key <key>      Override API key for this run\n"
        "      --goal <objective>   Set an active goal with goal_update/goal_complete tools\n"
        "  -e, --extension <file.js>  Load a plain JS extension in embedded QuickJS\n"
        "      --no-mcp             Skip connecting configured MCP servers\n"
        "      --list-models [q]    List built-in models and exit\n"
        "  -c, --continue           Continue the most recent session for this directory\n"
        "  -r, --resume             List saved sessions and exit (pass --session <file> to open)\n"
        "      --session <file>     Load/append a specific JSONL session file\n"
        "      --no-session         Disable session persistence\n"
        "      --export <in> [out]  Export a JSONL session to HTML and exit\n"
        "  -v, --version            Print version and exit\n"
        "  -h, --help               Show this help\n"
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
    const PiModelInfo *models = pi_model_catalog(&count);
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
    if (strcmp(sub, "status") == 0) {
        size_t n = 0;
        const char *const *provs = pi_provider_names(&n);
        printf("Provider authentication (~/.pi/agent/auth.json + env):\n");
        for (size_t i = 0; i < n; i++) {
            PiAuthStatus st = pi_auth_status(provs[i], NULL);
            if (st != PI_AUTH_NONE || pi_oauth_supports_provider(provs[i])) {
                printf("  %-16s %s%s\n", provs[i], pi_auth_status_label(st),
                    pi_oauth_supports_provider(provs[i]) ? " (supports OAuth)" : "");
            }
        }
        return 0;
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
        bool force_key = false;
        for (int i = 4; i < argc; i++) if (strcmp(argv[i], "--api-key") == 0) force_key = true;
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

int main(int argc, char **argv) {
    const char *argv0 = argv[0];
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
    const char *provider_opt = NULL;
    const char *model_opt = NULL;
    const char *api_key_opt = NULL;
    PiThinkingLevel thinking = PI_THINK_OFF;
    bool thinking_set = false;
    bool cont_session = false;
    bool resume_list = false;
    const char *session_file = NULL;
    bool no_session = false;
    bool no_mcp = false;
    const char *goal_opt = NULL;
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
        } else if (!stop_opts && strcmp(a, "--provider") == 0 && i + 1 < argc) {
            provider_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--model") == 0 && i + 1 < argc) {
            model_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--api-key") == 0 && i + 1 < argc) {
            api_key_opt = argv[++i];
        } else if (!stop_opts && strcmp(a, "--thinking") == 0 && i + 1 < argc) {
            if (!pi_parse_thinking(argv[++i], &thinking)) {
                fprintf(stderr, "error: invalid --thinking level (off|low|medium|high)\n");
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
        } else if (!stop_opts && strcmp(a, "--no-session") == 0) {
            no_session = true;
        } else if (!stop_opts && strcmp(a, "--no-mcp") == 0) {
            no_mcp = true;
        } else if (!stop_opts && strcmp(a, "--goal") == 0 && i + 1 < argc) {
            goal_opt = argv[++i];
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

    if (export_in) {
        char *out = export_out ? pi_strdup(export_out) : NULL;
        if (!out) {
            StrBuf ob; sb_init(&ob);
            sb_printf(&ob, "%s.html", export_in);
            out = sb_take(&ob);
        }
        char err[256];
        bool ok = pi_session_export_html(export_in, out, err, sizeof(err));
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
        if (n == 0) printf("No saved sessions for %s\n", cwd);
        for (size_t i = 0; i < n; i++) printf("%s\n", list[i]);
        pi_session_free_list(list, n);
        sb_free(&prompt_sb);
        free(cwd);
        return 0;
    }

    PiSettings settings;
    pi_settings_load(&settings);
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

    bool is_rpc = (strcmp(mode, "rpc") == 0);
    bool is_json = (strcmp(mode, "json") == 0);
    bool interactive = !print_mode && !is_rpc && !is_json && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);

    PiAgent ag;
    pi_agent_init(&ag, cwd, model, api_key_opt, thinking, !no_session, interactive);
    if (model == &custom_model) {
        ag.custom_model = custom_model;
        ag.model = &ag.custom_model;
    }
    if (goal_opt && goal_opt[0]) {
        pi_goal_start(&ag.goal, goal_opt);
        pi_agent_refresh_system(&ag);
    }
    pi_agent_load_js_ext(&ag, js_exts, js_ext_count);
    pi_agent_load_mcp(&ag, no_mcp);

    if (session_file) {
        pi_session_load(&ag.session, session_file);
    } else if (cont_session) {
        char *latest = pi_session_find_latest(cwd);
        if (latest) {
            pi_session_load(&ag.session, latest);
            free(latest);
        }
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

        char *expanded = (combined.len > 0 || at_count > 0)
            ? pi_context_expand_at_files(cwd, combined.data ? combined.data : "", at_files, at_count)
            : NULL;
        sb_free(&combined);

        if (is_json) {
            if (!expanded || !expanded[0]) {
                fprintf(stderr, "error: --mode json requires a prompt\n");
                rc = 1;
            } else {
                rc = pi_run_json(&ag, expanded);
            }
        } else if (print_mode || !interactive) {
            if (!expanded || !expanded[0]) {
                fprintf(stderr, "error: no prompt provided (run interactively in a terminal or pass a prompt)\n");
                rc = 1;
            } else {
                rc = pi_run_print(&ag, expanded);
            }
        } else {
            rc = pi_run_tui(&ag, expanded, argv0);
        }
        free(expanded);
    }

    pi_agent_free(&ag);
    sb_free(&prompt_sb);
    free(cwd);
    return rc;
}
