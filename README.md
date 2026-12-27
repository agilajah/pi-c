<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="assets/banner.png">
    <img alt="pi-c — Native C23 port of pi compiled with FTLC" src="assets/banner-dark.png" width="100%">
  </picture>
</p>

# pi-c

A native C23 port of [earendil-works/pi](https://github.com/earendil-works/pi) compiled with [FTLC](https://github.com/rysana-os/ftlc).

Instead of loading runtime plugins from JS/TS, you extend `pi-c` by dropping a `.c` file into `.pi/c-extensions/` and running `pi rebuild` (or `/rebuild` inside the chat) — FTLC recompiles the entire coding agent and every extension into a single **555 KB** executable in **~185 ms**.

## Measured Benchmarks (Apple Silicon M1 Pro, macOS)

![pi-c Benchmarks](assets/bench-card.png)

### Build, size & memory

| Metric | `ftlc` (0.4.25) | `clang -O3` |
|---|---|---|
| Clean build (19 `.c` files, 696 models) | **185.6 ms** | 2,598.9 ms (**14× slower**) |
| Binary size | **555.1 KB** | 258.6 KB |
| `pi rebuild` (+ new extension) | **153–189 ms** | — |
| Startup (`--list-models`, 696 models) | **14.35 ms** avg (8.12 ms min) | — |
| Peak RSS (startup) | **1.56 MB** | — |
| Peak RSS (end-to-end streaming reply) | **7.06 MB** | — |
| Mock-LLM streaming reply latency | **47.34 ms** avg (43.95 ms min) | — |

### Head-to-head vs original Node `pi` (`"reply with just the word ok"`)

| Harness | Model | First event / startup | TTFT | Total |
|---|---|---|---|---|
| **`pi-c`** | `google/gemini-4-neon` (`off`) | **30 ms** | **2.55 s** | **2.57 s** |
| **`pi-c`** | `google/gemini-4-neon` (`low`) | **23 ms** | **2.95 s** | **2.96 s** |
| **`pi` (Node)** | `google/gemini-4-neon` (`low`) | 9,826 ms | **17.33 s** | **17.82 s** |
| **`pi-c`** | `google/gemini-3.5-flash-lite` (`off`) | — | **0.84 s** | **0.85 s** |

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

## Extend by Recompiling

Create `.pi/c-extensions/hello.c`:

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

Then bake it right into the executable (~185 ms):

```sh
pi-c rebuild     # or type /rebuild inside the TUI to recompile & restart in place
pi-c ext list
```

Extensions are discovered from `ext/*.c` (built-in: `safety_guard`, `todo_tool`, `git_status`), `~/.pi/c-extensions/*.c`, and `<cwd>/.pi/c-extensions/*.c`. See [`include/pi_ext.h`](include/pi_ext.h) for the full API (`register_tool`, `register_command`, `register_hooks`).

## Keyboard Shortcuts & Commands

| Key / Command | Action |
|---|---|
| `Ctrl+L` / `/model` | Multi-word fuzzy model picker (**696 models, 22 providers**); `Enter` switches & saves default |
| `Ctrl+P` | Cycle next authenticated model |
| `Shift+Tab` / `/thinking` | Cycle/pick reasoning level (`off` / `low` / `medium` / `high`), saved automatically |
| `/login` / `/logout` | Sign in with an account (**OAuth / Device Code**) or API key (shared `~/.pi/agent/auth.json`) |
| `Ctrl+O` | Expand / collapse tool output cards |
| `Ctrl+T` | Show / hide thinking blocks |
| `PgUp` / `PgDn` | Scroll transcript |
| `/` and `@` | Live slash-command & workspace-file autocomplete popups |
| `!cmd` / `!!cmd` | Run bash and attach output to chat / run locally only |
| `/resume` | Browse and load saved JSONL sessions |
| `/compact` | Compact conversation history into a summary |
| `/rebuild` | Recompile `pi-c` + extensions with FTLC and `execv()` straight back into your session |
| `/settings`, `/hotkeys` | Preferences menu & keybinding reference |
| `Esc` / `Ctrl+C` / `Ctrl+D` | Interrupt live stream / clear line / exit |

## Auth & OAuth Compatibility

`pi-c` shares `~/.pi/agent/auth.json` (`0600`) with `earendil-works/pi`, preserving all other providers and extra fields untouched. It supports:

- **Account OAuth / Subscription login** (`/login` or `pi-c auth login <provider>`):
  - `openai-codex` (ChatGPT Plan — browser PKCE via `localhost:1455` + auto-refresh)
  - `github-copilot` (GitHub device code + Copilot session token exchange + auto-refresh)
  - `kimi-coding` (Kimi Code RFC 8628 device flow + auto-refresh)
  - `anthropic` (Claude Pro/Max PKCE paste-code flow + auto-refresh)
  - Existing `google-ai-ultra` OAuth tokens in `~/.pi/agent/auth.json` are read directly (interactive DPoP login not yet implemented in C).
- **API keys**: stored as `{ "type": "api_key", "key": "..." }` (including `!command` shell lookup), or read from standard env vars (`ANTHROPIC_API_KEY`, `OPENAI_API_KEY`, `GEMINI_API_KEY`, `OPENROUTER_API_KEY`, etc.).

## Features

- **Fullscreen TUI**: alternate screen buffer, flicker-free synchronized rendering, framed user blocks, dark-green collapsible tool cards, thinking-colored editor border with live phase & elapsed timer (`Connecting` / `Thinking` / `Streaming`), and `ttft` footer toast.
- **Modes**: interactive TUI, `-p`/`--print`, `--mode json` (JSONL event stream), `--mode rpc` (JSONL stdin/stdout control).
- **7 built-in coding tools**: `read`, `write`, `edit` (exact unique match), `bash` (process-group timeout + kill), `grep`, `find`, `ls`.
- **3 built-in compile-in extensions**: `safety_guard` (dangerous bash & `.env` protection with TUI confirm dialog), `todo_tool` (`todo` LLM tool + `/todo`), `git_status` (branch/status context + `/git`).
- **696 models across 22 providers** synced from [models.dev](https://models.dev/api.json) (refresh anytime with `pi-c update-models` or `make sync-models`), plus `~/.pi/agent/models.json` overlays and `PI_BASE_URL`.
- **Sessions & Context**: append-only JSONL sessions under `~/.pi/c-sessions/`, `--continue`, `--resume`, `--session`, `--no-session`, `--export <in.jsonl> [out.html]`, project-scoped `AGENTS.md`/`CLAUDE.md`/`.pi/SYSTEM.md` (never walks into `~/.git`), `@file` attachments, and `SKILL.md` discovery.
- **HTTPS streaming**: system `curl` over pipes with `--http2`, fast IPv4 fallback, and credentials passed in a `0600` temp config file (never exposed in argv).

## Launch Video & Brand Kit

- **Launch video:** [`assets/pi-c-launch.mp4`](assets/pi-c-launch.mp4) — 18s, 1080p60 FTLC light-speed launch film rendered with Bloodshot (6 kinetic acts: tilted C23 code warp, 3D liquid-chrome `π` with counter-rotating Alcubierre warp rings, provider mosaic, split-screen build/TTFT races, fusion collision, and orbital finale + 120 BPM score).
- **Hero banners:** [`assets/banner-dark.png`](assets/banner-dark.png) / [`assets/banner.png`](assets/banner.png) (plus matching `.svg` sources).
- **Logos:** [`assets/logo-dark.png`](assets/logo-dark.png) / [`assets/logo.png`](assets/logo.png) (512×512 @2×, plus `.svg` sources).
- **Benchmark card:** [`assets/bench-card.png`](assets/bench-card.png) (1280×720 @2×, plus `.svg` source).
- **GitHub Social Preview:** [`assets/social-card.png`](assets/social-card.png) (1280×640 @2×) — ready to upload under *Repo Settings → Social preview*.

## License

MIT — see [LICENSE](LICENSE).
