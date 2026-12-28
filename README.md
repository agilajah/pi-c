<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="assets/banner.png">
    <img alt="pi-c — Native C23 port of pi compiled with FTLC" src="assets/banner.png" width="100%">
  </picture>
</p>

# pi-c

A native C23 port of [earendil-works/pi](https://github.com/earendil-works/pi) compiled with [FTLC](https://github.com/rysana-os/ftlc).

Instead of shipping a 99 MB Node.js bundle, `pi-c` compiles the entire coding agent — fullscreen TUI, native HTTP/1.1 keep-alive client, 696 models, OAuth, MCP client, Goals, parallel Subagents, compile-in C extensions, and an embedded [QuickJS-ng](https://github.com/quickjs-ng/quickjs) sandbox for `codemode` & plain JS extensions — into a single **1.9 MB** executable. Extending it in C is just dropping a `.c` file into `.pi/c-extensions/` and running `pi-c rebuild` (~750–850 ms with cached QuickJS object via FTLC).

## Measured Benchmarks (Apple Silicon M1 Pro, macOS)

![pi-c Benchmarks](assets/bench-card.png)

Measured head-to-head using [`arhen/pi-blood`'s own `bench/compare.py`](https://github.com/arhen/pi-blood/blob/main/bench/compare.py) (pinned official macOS ARM64 releases, SHA-256 verified, randomized round order, Activity Monitor `peak MB` via `proc_pid_rusage`, full message/tool/file-edit validation on every run — zero special flags for `pi-c`).

### Speed & size across 6 Pi ports (lower is better; ms unless noted)

| Benchmark | [pi 1.12.0](https://github.com/earendil-works/pi) *(standalone)* | [pi-rust](https://github.com/yannelli/pi-rust) *(0.13.26)* | [rpi](https://github.com/bigfish1913/pi-rust) *(1.5.0)* | [pi_agent_rust](https://github.com/Dicklesworthstone/pi_agent_rust) *(0.9.0)* | [pi-blood](https://github.com/arhen/pi-blood) *(0.1.5 / Blood 0.0.23)* | **pi-c** *(0.1.0 / FTLC)* |
|---|---:|---:|---:|---:|---:|---:|
| **Binary size** | 99 MB | 69 MB | 54 MB | 58 MB | 14 MB | 🏆 **1.9 MB** |
| **Print a reply** | 428 | 40.6 | 257 | 55.4 | 19.5 | 🏆 **8.20** |
| **Print a reply (git + rules + 50 skills)** | 478 | 48.7 | 270 | 66.4 | 32.9 | 🏆 **8.92** |
| **Resume 2,000 messages** | 478 | 79.6 | 365 | 789 | 55.5 | 🏆 **15.2** |
| **20 bash calls** *(1 call/turn)* | 626 | 215 | 467 | 1,265 | 🏆 **139** *(21 conn)* | 193 *(**1 conn**)* |
| **10 reads & 10 edits** *(multi-edit)* | 634 | 77.5 | 331 | 326 | 66.4 | 🏆 **18.2** |
| **Command printing 6.9 MB** | 742 | 362 | 698 | 2,950 | 313 | 🏆 **250** |
| **Codemode: JS CPU loop (20M)** | 2,176 | 849 | – | – | 🏆 **845** | 1,774 |
| **One HTTPS request (`example.com`)** | 579 | 140 | 415 | 184 | 522 | 🏆 **117** |

### Peak memory footprint (Activity Monitor `peak MB`, lower is better)

| Benchmark | pi 1.12.0 | pi-rust | rpi | pi_agent_rust | pi-blood | **pi-c** |
|---|---:|---:|---:|---:|---:|---:|
| **Print a reply** | 61.5 MB | 21.3 MB | 8.52 MB | 22.6 MB | 7.92 MB | 🏆 **1.23 MB** |
| **Resume 2,000 messages** | 70.2 MB | 41.1 MB | 17.8 MB | 78.0 MB | 29.2 MB | 🏆 **4.73 MB** |
| **10 reads & 10 edits** | 65.4 MB | 21.8 MB | 10.8 MB | 23.4 MB | 9.86 MB | 🏆 **1.58 MB** |
| **Command printing 6.9 MB** | 92.0 MB | 23.4 MB | 10.3 MB | 63.3 MB | 18.5 MB | 🏆 **8.86 MB** |
| **Codemode: JS CPU loop** | 110 MB | 21.6 MB | – | – | 8.95 MB | 🏆 **1.50 MB** |

> **Honest caveats before quoting these numbers:**
> - **Local HTTP mock vs real models:** Most rows run against a local HTTP/1.1 mock server; with real cloud LLMs, model inference latency dominates wall time.
> - **HTTP vs HTTPS transport:** `pi-c` uses a zero-dependency native POSIX socket HTTP/1.1 keep-alive client for `http://` and delegates `https://` to system `curl --http2` (no bundled TLS library, which is why the binary stays 1.9 MB and single HTTPS startup is 117 ms, though multi-turn `https://` sessions do not reuse one persistent TLS socket yet).
> - **Where other ports win:** `pi-blood` is faster on 20 sequential 1-per-turn `bash` calls (`139 ms` vs `193 ms`, though `pi-c` batches parallel `bash` calls in the same turn and reuses 1 TCP connection vs 21). `pi-blood` (`845 ms`) and `pi-rust` (`849 ms`) are faster on the 20M QuickJS CPU loop because FTLC compiles QuickJS in ~1.8 s with lighter codegen than LLVM/clang `-O2` (compiling `quickjs-amalgam.c` with `cc -O2` brings `pi-c` down to parity).
> - **Parity scope:** `pi-blood` has ported 6,529 upstream Pi unit tests; `pi-c` now has 340+ unit tests + 9 E2E/PTY tests covering the core agent, TUI, **1,500+ models across 47 providers** synced with `earendil-works/pi` (`opencode`, `opencode-go`, `google-vertex` Express Mode + `gcloud` ADC, `ollama` Local + Cloud, `nvidia`, `huggingface`, `minimax`, `vercel-ai-gateway`, `cloudflare-workers-ai`, `cloudflare-ai-gateway`, `amazon-bedrock` with pure-C SigV4, `baseten`, `zai`, `xiaomi`, `qwen-token-plan`, etc.), custom `keybindings.json`, themes, prompt templates, modes (`default`/`plan`/`review`/`fast`), session branching/forking, package manager, **T3 Code / ACP official CLI integration** (`agy-acp` / `gemini-acp`), OAuth (`openai-codex`, `github-copilot`, `kimi-coding`, `anthropic`), MCP tools/resources/prompts/auth headers, Goals, Subagents, Codemode, JS extension hooks, and compile-in C extensions.

Run the local benchmark suite yourself with `make bench`.

## Quick Start

```sh
# 1. Install FTLC (optional — Makefile falls back to cc if missing)
curl -fsSL https://ftlc.sh | bash

# 2. Build, test, and install as `pi-c` (does not overwrite Node `pi`)
make
make test
make install   # installs to ~/.local/bin/pi-c

# 3. Sign in or set an API key, then run
pi-c auth status
pi-c
```

## Extend in C (Compile-In) or Plain JS (QuickJS)

**Option 1 — Compile-in C extension (zero runtime overhead):** create `.pi/c-extensions/hello.c`:

```c
#include "pi_ext.h"
#include <stdio.h>

static int hello_cmd(const char *args, void *ud) {
    (void)ud;
    printf("hello %s!\n", args && args[0] ? args : "world");
    return 0;
}

PI_EXTENSION(hello) {
    api->set_metadata(api, "hello", "0.1.0", "Tiny compile-in command");
    PiExtCommand cmd = { "hello", "Print a greeting", hello_cmd, NULL };
    api->register_command(api, &cmd);
}
```

Then bake it right into the executable:

```sh
pi-c rebuild     # or type /rebuild inside the TUI to recompile & restart in place
pi-c ext list
```

**Option 2 — Plain JavaScript extension (no Node.js, no build step):** drop a `.js` file into `.pi/js-extensions/` (or pass `-e my_tool.js`):

```js
pi.registerTool({
  name: "double_num",
  description: "Doubles a number",
  parameters: { type: "object", properties: { n: { type: "number" } } },
  execute(args) { return { result: args.n * 2 }; }
});
```

QuickJS is initialized lazily only when `codemode` or a `.js` extension is used — zero startup or memory cost otherwise.

## Keyboard Shortcuts & Commands

| Key / Command | Action |
|---|---|
| `Ctrl+L` / `/model` | Multi-word fuzzy model picker (**1,500+ models, 47 providers**); `Enter` switches & saves default |
| `Ctrl+P` | Cycle next authenticated model (filtered by `--models` globs if set) |
| `Shift+Tab` / `/thinking` | Cycle/pick reasoning level (`off` / `minimal` / `low` / `medium` / `high` / `xhigh`), saved automatically |
| `/mode` | Switch agent mode (`default`, `plan` read-only, `review` read-only, `fast`) |
| `/theme` | Switch TUI theme live (`dark`, `light`, `orbital`, `blood`, or custom JSON hex file) |
| `/tree`, `/rewind`, `/fork`, `/name` | Rewind/branch session history, fork into a new JSONL file, or name the session |
| `/templates` | List discovered prompt templates (`.pi/prompts/*.md`, invoke via `/<name> [args]`) |
| `/copy` | Copy the last assistant reply to the clipboard (`pbcopy` / `wl-copy` / `xclip`) |
| `/paste` | Attach an image from the macOS clipboard for vision models (`@image.png` works everywhere) |
| `/login` / `/logout` | Sign in with an account (**OAuth / Device Code**) or API key (shared `~/.pi/agent/auth.json`) |
| `/mcp` | Inspect connected MCP servers & tools (configure via `pi-c mcp add/list/remove`) |
| `/goal` | Set/track a persistent project goal (`--goal "..."`, conditional `goal_update` / `goal_complete` tools) |
| `/subagents` | Inspect subagent runs executed in the current session |
| `Ctrl+O` / `Ctrl+T` | Toggle tool output cards / thinking blocks |
| `PgUp` / `PgDn` / mouse wheel | Scroll transcript (even while streaming; typing queues a follow-up prompt) |
| `/` and `@` | Live slash-command & workspace-file autocomplete popups |
| `!cmd` / `!!cmd` | Run bash and attach output to chat / run locally only |
| `/resume`, `/compact` | Browse saved JSONL sessions (supports Pi v3 format) / compact history |
| `/rebuild` | Recompile `pi-c` + C extensions with FTLC and `execv()` straight back into your session |
| `/settings`, `/hotkeys` | Preferences menu & keybinding reference |
| `Esc` / `Ctrl+C` / `Ctrl+D` | Interrupt live stream / clear line / exit |

## Auth & OAuth Compatibility

`pi-c` shares `~/.pi/agent/auth.json` (`0600`) with `earendil-works/pi`, preserving all other providers and extra fields untouched. It supports:

- **Account OAuth / Subscription login** (`/login` or `pi-c auth login <provider>`):
  - `openai-codex` (ChatGPT Plan — browser PKCE via `localhost:1455` + auto-refresh)
  - `github-copilot` (GitHub device code + Copilot session token exchange + auto-refresh)
  - `kimi-coding` (Kimi Code RFC 8628 device flow + auto-refresh)
  - `anthropic` (Claude Pro/Max PKCE paste-code flow + auto-refresh)
- **Ban-safe Google integration (T3 Code / ACP route)**: `pi-c` does **not** run unofficial Google consumer OAuth flows or extract personal tokens. Instead, it connects over standard JSON-RPC 2.0 **Agent Client Protocol (ACP)** stdio directly to Google's official, unmodified CLIs:
  - `agy-acp` (aliases `agy`, `antigravity`): spawns `agy acp --stdio` (sign in officially with `pi-c auth login agy-acp` / `agy acp --login`)
  - `gemini-acp` (alias `gemini-cli`): spawns `gemini --acp` (uses official Gemini CLI auth)
  - For direct HTTP API calls, use official API keys (`GEMINI_API_KEY` / `GOOGLE_API_KEY` for `google`), **`google-vertex`** (supports **both** Express Mode API key via `GOOGLE_CLOUD_API_KEY` / `/login` → API key **and** `gcloud` ADC with auto-token & auto-project detection), **`opencode` / `opencode-go`** (`OPENCODE_API_KEY`, multi-wire Anthropic/Google/OpenAI + `x-opencode-session`), **`ollama`** (local `127.0.0.1:11434/v1` by default, auto-switches to Ollama Cloud `https://ollama.com/v1` when `OLLAMA_API_KEY` is set), plus all upstream `pi` API-key providers.
- **API keys**: stored as `{ "type": "api_key", "key": "..." }` (including `!command` shell lookup), or read from standard env vars (`ANTHROPIC_API_KEY`, `OPENAI_API_KEY`, `GEMINI_API_KEY`, `OPENROUTER_API_KEY`, etc.).

## Features

- **Fullscreen TUI**: alternate screen buffer, flicker-free synchronized rendering, framed user blocks, dark-green collapsible tool cards, thinking-colored editor border with live phase & elapsed timer (`Connecting` / `Thinking` / `Streaming`), and `ttft` footer toast.
- **Modes**: interactive fullscreen TUI, inline `--tui-mode regular` REPL, `-p`/`--print`, `--mode json` (JSONL event stream), `--mode rpc` (JSONL stdin/stdout control including `set_thinking`, `set_mode`, `list_tools`, `compact`, `fork`, `set_name`, `get_messages`).
- **Agent Controls & CLI Parity**: `--system-prompt`, `--append-system-prompt`, `--tools`/`--exclude-tools`/`--no-tools`/`--no-builtin-tools`, `--models`, `--start-mode`, `--approve`/`--no-approve`, `--skill`/`--no-skills`, `--no-context-files`, `--no-extensions`, `--prompt-template`/`--no-prompt-templates`, `--theme`/`--use-theme`/`--no-themes`, `--offline` (`PI_OFFLINE`), `--agent-dir` (`PI_CODING_AGENT_DIR`), `--session-dir` (`PI_CODING_AGENT_SESSION_DIR`), `--session-id`, `--fork`, `--name`, partial session ID lookup, and `--export <in> [out.html|out.md]`.
- **Package Manager**: `pi-c install <git-url|github:owner/repo|local-dir> [-l]`, `remove`/`uninstall`, `list`, and `update` managing `packages.json` and auto-loading installed `skills`, `prompts`, `themes`, and `js-extensions`/`extensions`.
- **Auth CLI**: `pi-c auth status|list|check <provider>|print-bearer-token|login|logout`, plus `ANTHROPIC_AUTH_TOKEN` / `ANTHROPIC_OAUTH_TOKEN` env fallbacks.
- **JS Extension API**: `pi.registerTool(...)`, `pi.registerCommand(...)`, and `pi.on("before_turn"|"tool_call"|"tool_result"|"assistant_done", fn)` with block/inject support inside lazy-loaded QuickJS-ng.
- **Syntax Highlighting & Follow-up Queue**: fenced code blocks color keywords, strings, numbers, and comments; `edit` cards highlight red/green diffs; typing while streaming queues follow-up prompts automatically.
- **Auto-retry & Vision**: exponential-backoff retry on HTTP 429/5xx/529/network failures before first token, plus multimodal `PI_BLOCK_IMAGE` support across Anthropic, OpenAI, and Google.
- **9 built-in tools**: `read`, `write`, `edit` (single replacement or `"edits": [...]` batch), `bash` (concurrent `poll()` multiplexing for parallel batches, process-group timeout + kill), `grep`, `find`, `ls`, `codemode` (sandboxed QuickJS-ng async JS with `tools.<name>()`, `store()`/`load()`, `console.log()`, timeout guard), and `subagent` (isolated single or up to 8 parallel forked child agents with depth guard).
- **MCP client**: stdio JSON-RPC 2.0 and Streamable HTTP (`pi-c mcp add/auth/remove/list`, `--no-mcp`, `/mcp`), supporting tools (`mcp__<server>__<tool>`), resources (`mcp_list_resources` / `mcp_read_resource`), prompts (`/mcp:<server>:<prompt>`), and `${ENV_VAR}` header interpolation.
- **Cloud Providers & Pure-C SigV4**: `azure-openai` (`AZURE_OPENAI_ENDPOINT`, `api-key`), `google-vertex` (`GOOGLE_CLOUD_PROJECT` / `GOOGLE_CLOUD_LOCATION`), `cloudflare-ai-gateway` (`CLOUDFLARE_ACCOUNT_ID` / `CLOUDFLARE_GATEWAY_ID`), and `amazon-bedrock` (Converse API with bearer token or pure-C AWS SigV4 via `AWS_ACCESS_KEY_ID` / `AWS_SECRET_ACCESS_KEY` / `AWS_SESSION_TOKEN` — zero OpenSSL dependency).
- **Custom Keybindings**: override shortcuts globally (`~/.pi/agent/keybindings.json`) or per project (`.pi/keybindings.json`), including `model_selector`, `cycle_model`, `cycle_thinking`, `toggle_tools`, `toggle_thinking`, `scroll_up`, `scroll_down`, `open_tree`, and `fork`.
- **Built-in Goals**: `--goal "<objective>"` and `/goal`, persisted in `.pi/goal.json`; `goal_update` and `goal_complete` are only injected into the model's tool schema while a goal is active.
- **3 built-in compile-in C extensions**: `safety_guard` (dangerous bash & `.env` protection with TUI confirm dialog), `todo_tool` (`todo` LLM tool + `/todo`), `git_status` (zero-fork `.git/HEAD` reader + `/git`).
- **696 models across 22 providers** synced from [models.dev](https://models.dev/api.json) (refresh anytime with `pi-c update-models` or `make sync-models`), plus `~/.pi/agent/models.json` overlays and `PI_BASE_URL`.
- **Sessions & Context**: append-only JSONL sessions under `~/.pi/c-sessions/` (with upstream Pi v3 JSONL loader compatibility), `--continue`, `--resume`, `--session`, `--no-session`, `--export <in.jsonl> [out.html]`, project-scoped `AGENTS.md`/`CLAUDE.md`/`.pi/SYSTEM.md` (never walks into `~/.git`), `@file` attachments, and `SKILL.md` frontmatter discovery (`~/.agents/skills`, `~/.pi/skills`, `.pi/skills`).
- **Networking**: native POSIX socket HTTP/1.1 client with persistent keep-alive & chunked SSE streaming for `http://`, plus `curl --http2` with `0600` temp config files for `https://`.

## Launch Video & Brand Kit

- **Launch video:** [`assets/pi-c-launch.mp4`](assets/pi-c-launch.mp4) — 18s, 1080p film rendered with Bloodshot (deep-space orbital dawn with mirror-silver SDF `π` & optical glass ring, bright sunlit daylight sky, light-mode editorial benchmarks, and `PI-C / FTLC` sunrise horizon lockup + uplifting D-major score).
- **Hero banners:** [`assets/banner-dark.png`](assets/banner-dark.png) / [`assets/banner.png`](assets/banner.png) (plus matching `.svg` sources).
- **Logos:** [`assets/logo-dark.png`](assets/logo-dark.png) / [`assets/logo.png`](assets/logo.png) (512×512 @2×, plus `.svg` sources).
- **Benchmark card:** [`assets/bench-card.png`](assets/bench-card.png) (1280×720 @2×, plus `.svg` source).
- **GitHub Social Preview:** [`assets/social-card.png`](assets/social-card.png) (1280×640 @2×) — ready to upload under *Repo Settings → Social preview*.

## License

MIT — see [LICENSE](LICENSE). QuickJS-ng in `vendor/quickjs/` is MIT-licensed (see [`vendor/quickjs/LICENSE`](vendor/quickjs/LICENSE)).
