<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="assets/banner.png">
    <img alt="pi-c: Native C port of pi compiled with FTLC" src="assets/banner.png" width="100%">
  </picture>
</p>

# pi-c

A native C port of [earendil-works/pi](https://github.com/earendil-works/pi), compiled with [FTLC](https://github.com/rysana-os/ftlc).

It compiles the coding agent into a single ~2.9 MB executable: fullscreen TUI, warm `--mode rpc` daemon, upstream Pi v3 JSONL sessions, 2,015 built-in models across 50+ providers, MCP client, Swarm mode, `ask`, and two extension tiers (plain JS via embedded QuickJS-ng, or compile-in C extensions rebuilt in under a second).

[Architecture](ARCHITECTURE.md) · [Launch video (18s)](assets/pi-c-launch.mp4)

## Quick Start

```sh
# Optional: install FTLC (Makefile falls back to cc if missing)
curl -fsSL https://ftlc.sh | bash

# Build, test, and install as `pi-c` (leaves Node `pi` untouched)
make
make test
make install

pi-c auth status
pi-c
```

## Benchmarks

![pi-c Benchmarks](assets/bench-card.png)

Measured on a quiet dedicated Linux x86_64 VM (AMD EPYC, 4 vCPU, 8 GB RAM, `n=7` rounds) with [`arhen/pi-blood`'s `bench/compare.py`](https://github.com/arhen/pi-blood/blob/main/bench/compare.py) against a local HTTP mock server. `pi-blood 0.1.13` vs `pi-c 0.1.1` ran head-to-head at `load 0.1-0.2`; other ports are from the earlier `n=7` Linux baseline (`load 0.8-0.9`). Peak RAM uses macOS Activity Monitor footprint (`proc_pid_rusage`) from Apple Silicon M1 Pro because Linux `wait4().ru_maxrss` inherits the parent Python process footprint (`~32.3 MB`). Run locally with `make bench`.

| Benchmark | pi 1.12.0 | pi-blood 0.1.13 | pi-c 0.1.1 |
|---|---:|---:|---:|
| Binary size (Linux x64) | 118 MB | 17.3 MB | 🏆 **2.9 MB** |
| Print a reply | 774 ms | 24.4 ms | 🏆 **11.4 ms** |
| Resume 2,000 messages | 718 ms | 81.5 ms | 🏆 **23.9 ms** |
| 20 bash calls (1 call/turn) | 844 ms | 129 ms | 🏆 **75.6 ms** |
| 20 bash calls w/ listening ext | - | 284 ms | 🏆 **85.0 ms** |
| 10 reads & 10 edits | 839 ms | 83.5 ms | 🏆 **29.6 ms** |
| Command printing 6.9 MB | 1,183 ms | 508 ms | 🏆 **43.5 ms** |
| Peak RAM (print reply, macOS) | 62.5 MB | 7.89 MB | 🏆 **1.41 MB** |

<details>
<summary>Full 6-port comparison & caveats</summary>

Speed on Linux x86_64 (AMD EPYC, 4 vCPU, `n=7` rounds, lower is better):

| Benchmark | [pi 1.12.0](https://github.com/earendil-works/pi) | [pi-rust](https://github.com/yannelli/pi-rust) (1.4.7) | [rpi](https://github.com/bigfish1913/pi-rust) (1.5.0) | [pi_agent_rust](https://github.com/Dicklesworthstone/pi_agent_rust) (0.9.0) | [pi-blood](https://github.com/arhen/pi-blood) (0.1.13) | pi-c (0.1.1 / FTLC) |
|---|---:|---:|---:|---:|---:|---:|
| Binary size | 118 MB | 76.6 MB | 61.3 MB | 87.8 MB | 17.3 MB | 🏆 **2.9 MB** |
| Print a reply | 774 | 46.9 | 24.4 | 81.2 | 24.4 | 🏆 **11.4** |
| Print a reply (git + rules + 50 skills) | 761 | 51.9 | 61.7 | 88.3 | 52.9 | 🏆 **15.7** |
| Resume 2,000 messages | 718 | 98.0 | 139 | 936 | 81.5 | 🏆 **23.9** |
| 20 bash calls (1 call/turn) | 844 | 115 | 126 | 1,091 | 129 (21 conn) | 🏆 **75.6** (1 conn) |
| 20 bash calls w/ listening ext | - | - | - | - | 284 | 🏆 **85.0** |
| 10 reads & 10 edits | 839 | 88.5 | 102 | 226 | 83.5 | 🏆 **29.6** |
| Command printing 6.9 MB | 1,183 | 79.4 | 395 | 1,999 | 508 | 🏆 **43.5** |
| Codemode: JS CPU loop (20M) | 2,804 | 🏆 **844** | - | - | 879 | 1,153 |
| One HTTPS request (`example.com`) | 781 | 88.8 | 🏆 **51.7** | 123 | 51.9 | 65.6 |

Peak memory on macOS M1 Pro (`proc_pid_rusage` Activity Monitor footprint, lower is better):

| Benchmark | pi 1.12.0 | pi-rust | rpi | pi_agent_rust | pi-blood | pi-c |
|---|---:|---:|---:|---:|---:|---:|
| Print a reply | 62.5 MB | 20.3 MB | 8.47 MB | 22.9 MB | 7.89 MB | 🏆 **1.41 MB** |
| Resume 2,000 messages | 71.6 MB | 41.2 MB | 17.5 MB | 77.4 MB | 29.8 MB | 🏆 **5.05 MB** |
| 10 reads & 10 edits | 65.9 MB | 21.8 MB | 10.8 MB | 23.5 MB | 9.77 MB | 🏆 **1.72 MB** |
| Command printing 6.9 MB | 93.1 MB | 24.6 MB | 10.3 MB | 63.1 MB | 18.3 MB | 🏆 **2.05 MB** |
| Codemode: JS CPU loop | 106 MB | 22.4 MB | - | - | 9.03 MB | 🏆 **1.66 MB** |

Caveats:
- Speed rows ran in an isolated Firecracker KVM Linux x86_64 VM (`n=7` rounds, 0 loud runs). In the fresh `pi-blood 0.1.13` vs `pi-c 0.1.1` run (`load 0.1-0.2`), `pi-c` ranges were tight: reply `11.3-12.7 ms`, resume `21.2-26.7 ms`, 20 bash calls `64.2-78.7 ms`, 6.9 MB bash `42.6-48.2 ms`. Against real cloud models, inference latency dominates wall time.
- `pi-c` uses native POSIX sockets with keep-alive for `http://` and delegates `https://` to system `curl --http2` (no bundled TLS library). On the HTTPS row, `PI_OFFLINE` was unset so `pi-c` hit `https://example.com` directly (`65.6 ms`, `61.3-78.4 ms`).
- `pi-rust` (`844 ms`) and `pi-blood 0.1.13` (`879 ms`) beat `pi-c` (`1,153 ms`) on the 20M QuickJS CPU loop because FTLC compiles QuickJS with lighter codegen than LLVM/clang `-O2`. `rpi` (`51.7 ms`) and `pi-blood 0.1.13` (`51.9 ms`) edge out `pi-c` (`65.6 ms`) on the single HTTPS request.
- Streaming bash capture uses a bounded head/tail ring buffer, keeping peak RAM on the 6.9 MB bash output test at `2.05 MB` (down from `8.86 MB`).
- `pi-blood` has ported 6,529 upstream Pi unit tests; `pi-c` currently has 622 unit tests, 18 E2E/PTY/stress/conformance suites, and a `make test-san` CI job (ASan + LSan + UBSan + 300-turn warm RPC daemon soak test: `3.51 MB` to `3.56 MB`, `+52 KB` RSS, 0 leaks). See [`parity/matrix.tsv`](parity/matrix.tsv) or run `make parity` (49/49 done, 100.0%).

</details>

## Compatibility & Plugins

The core stays aligned with upstream `pi`: shared `~/.pi/agent/auth.json` and `settings.json`, v3 JSONL sessions, `AGENTS.md`, `SKILL.md`, and `.pi/mcp.json`. Run `make sync-upstream` to compare against your installed `@earendil-works/pi` version. See [ARCHITECTURE.md](ARCHITECTURE.md) for the full Core vs Plugin split.

**JS extensions** (upstream `export default function (pi)` style, lazy QuickJS-ng with zero cost when unused). Place `.js` files in `~/.pi/agent/extensions/` or `.pi/extensions/`, or pass `-e file.js`:

```js
export default function (pi) {
  pi.registerTool({
    name: "double_num",
    description: "Doubles a number",
    readonly: true,
    parameters: { type: "object", properties: { n: { type: "number" } } },
    execute(_id, params) {
      return { content: [{ type: "text", text: String(params.n * 2) }] };
    }
  });
}
```

**Compile-in C extensions** (zero runtime overhead). Drop a `.c` file in `.pi/c-extensions/` and run `pi-c rebuild`:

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

## Auth & Providers

`pi-c` shares `~/.pi/agent/auth.json` (`0600`) with `earendil-works/pi` and supports `/login` or `pi-c auth login <provider>`:

- Account OAuth / device code: `openai-codex`, `github-copilot`, `kimi-coding`, `anthropic`.
- Official Google CLIs over ACP stdio (no unofficial consumer OAuth): `agy-acp` (`agy acp --stdio`) and `gemini-acp` (`gemini --acp`).
- API-key and local providers: `google`, `google-vertex` (Express API key and `gcloud` ADC), `fireworks-ai` (including Nexus auto router via `--provider fireworks-ai --model nexus` or `accounts/fireworks/routers/auto`), `opencode`, `opencode-go`, `ollama` (local and cloud), `amazon-bedrock` (pure-C SigV4), `openrouter`, custom `models.json` gateways (`api`, `apiKey`, `headers`, `cost`), and the rest of the upstream catalog.

## Extensions

Bundled C extensions (`ext/*.c`, zero runtime overhead):
- `web_fetch` & `web_search` (`/fetch`): clean HTML stripping + Tavily/Brave/Exa/keyless DuckDuckGo search.
- `checkpoint` & `/undo`: automatic working-tree snapshots via temporary git index (never touches `HEAD` or `.git/index`).
- `lsp` (`/lsp`): lazy JSON-RPC client for `clangd`, `rust-analyzer`, `typescript-language-server`, `gopls`, `pyright`/`pylsp`, or `PI_LSP_CMD`.
- `swarm` (`/swarm`), `ask`, `todo` (`/todo`), `git_status` (`/git`), and `safety_guard` (`/guard`).

Starter JS extensions (`examples/extensions/*.js`, loaded with `-e` or copied into `.pi/extensions/`): `cost_guard.js`, `git_review.js`, `auto_verify.js` (with settle gate), and `subagent_map.js` (glob fan-out over parallel subagents).

## Modes & Shortcuts

| Flag / Key | Purpose |
|---|---|
| `pi-c` / `--tui-mode regular` | Fullscreen TUI or inline REPL |
| `-p` / `--fast` / `--mode json` / `--mode rpc` | One-shot print, fast agent call (skips MCP/ext/skills/templates/session, `thinking=off`), JSONL stream, or warm RPC daemon |
| `Ctrl+L` / `/model` | Fuzzy model picker (2,015 built-in models, in sync with upstream `pi-ai`) |
| `Shift+Tab` / `/thinking` | Cycle reasoning level (`off` to `xhigh`) |
| `/login` / `/logout` | Account OAuth, ACP CLI login, or API keys |
| `/mode` | Switch mode (`default`, `plan`, `review`, `fast`) |
| `/swarm` | Parallel workers in git worktrees with model mixing and shared board |
| `ask` tool | Model asks clarifying questions in terminal or over RPC (`ask_request`) |
| `make parity` | Live parity ledger (`parity/matrix.tsv`) and `make sync-upstream` diff |
| `/compact` / `/resume` / `/fork` | Manage v3 JSONL sessions |
| `/rebuild` | Recompile `pi-c` with C extensions and restart in place |

Run `pi-c --help` or type `/hotkeys` inside the TUI for all flags and bindings.

## License

MIT. See [LICENSE](LICENSE). QuickJS-ng in `vendor/quickjs/` is MIT-licensed ([`vendor/quickjs/LICENSE`](vendor/quickjs/LICENSE)).
