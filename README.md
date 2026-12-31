<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="assets/banner.png">
    <img alt="pi-c: Native C port of pi compiled with FTLC" src="assets/banner.png" width="100%">
  </picture>
</p>

# pi-c

A native C port of [earendil-works/pi](https://github.com/earendil-works/pi), compiled with [FTLC](https://github.com/rysana-os/ftlc).

It compiles the coding agent into a single ~2.3 MB executable: fullscreen TUI, warm `--mode rpc` daemon, upstream Pi v3 JSONL sessions, 1,606 models across 46 providers, MCP client, and two extension tiers (plain JS via embedded QuickJS-ng, or compile-in C extensions rebuilt in under a second).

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

Measured on Apple Silicon M1 Pro (macOS) with [`arhen/pi-blood`'s `bench/compare.py`](https://github.com/arhen/pi-blood/blob/main/bench/compare.py) against a local HTTP mock server, using Activity Monitor peak memory (`proc_pid_rusage`). Run locally with `make bench`.

| Benchmark | pi 1.12.0 | pi-blood 0.1.5 | pi-c 0.1.0 |
|---|---:|---:|---:|
| Binary size | 99 MB | 14 MB | 🏆 **1.9 MB** (2.3 MB current) |
| Print a reply | 428 ms | 19.5 ms | 🏆 **8.20 ms** |
| Peak RAM (print reply) | 61.5 MB | 7.92 MB | 🏆 **1.23 MB** |
| Resume 2,000 messages | 478 ms | 55.5 ms | 🏆 **15.2 ms** |
| 10 reads & 10 edits | 634 ms | 66.4 ms | 🏆 **18.2 ms** |
| One HTTPS request (`example.com`) | 579 ms | 522 ms | 🏆 **117 ms** |

<details>
<summary>Full 6-port comparison & caveats</summary>

Speed (ms unless noted, lower is better):

| Benchmark | [pi 1.12.0](https://github.com/earendil-works/pi) | [pi-rust](https://github.com/yannelli/pi-rust) (0.13.26) | [rpi](https://github.com/bigfish1913/pi-rust) (1.5.0) | [pi_agent_rust](https://github.com/Dicklesworthstone/pi_agent_rust) (0.9.0) | [pi-blood](https://github.com/arhen/pi-blood) (0.1.5 / Blood 0.0.23) | pi-c (0.1.0 / FTLC) |
|---|---:|---:|---:|---:|---:|---:|
| Binary size | 99 MB | 69 MB | 54 MB | 58 MB | 14 MB | 🏆 **1.9 MB** |
| Print a reply | 428 | 40.6 | 257 | 55.4 | 19.5 | 🏆 **8.20** |
| Print a reply (git + rules + 50 skills) | 478 | 48.7 | 270 | 66.4 | 32.9 | 🏆 **8.92** |
| Resume 2,000 messages | 478 | 79.6 | 365 | 789 | 55.5 | 🏆 **15.2** |
| 20 bash calls (1 call/turn) | 626 | 215 | 467 | 1,265 | 🏆 **139** (21 conn) | 193 (1 conn) |
| 10 reads & 10 edits | 634 | 77.5 | 331 | 326 | 66.4 | 🏆 **18.2** |
| Command printing 6.9 MB | 742 | 362 | 698 | 2,950 | 313 | 🏆 **250** |
| Codemode: JS CPU loop (20M) | 2,176 | 849 | - | - | 🏆 **845** | 1,774 |
| One HTTPS request (`example.com`) | 579 | 140 | 415 | 184 | 522 | 🏆 **117** |

Peak memory (MB, lower is better):

| Benchmark | pi 1.12.0 | pi-rust | rpi | pi_agent_rust | pi-blood | pi-c |
|---|---:|---:|---:|---:|---:|---:|
| Print a reply | 61.5 MB | 21.3 MB | 8.52 MB | 22.6 MB | 7.92 MB | 🏆 **1.23 MB** |
| Resume 2,000 messages | 70.2 MB | 41.1 MB | 17.8 MB | 78.0 MB | 29.2 MB | 🏆 **4.73 MB** |
| 10 reads & 10 edits | 65.4 MB | 21.8 MB | 10.8 MB | 23.4 MB | 9.86 MB | 🏆 **1.58 MB** |
| Command printing 6.9 MB | 92.0 MB | 23.4 MB | 10.3 MB | 63.3 MB | 18.5 MB | 🏆 **8.86 MB** |
| Codemode: JS CPU loop | 110 MB | 21.6 MB | - | - | 8.95 MB | 🏆 **1.50 MB** |

Caveats:
- Most rows hit a local HTTP/1.1 mock server. Against real cloud models, inference latency dominates wall time.
- `pi-c` uses native POSIX sockets with keep-alive for `http://` and delegates `https://` to system `curl --http2` (no bundled TLS library).
- `pi-blood` beats `pi-c` on 20 sequential 1-per-turn bash calls (`139 ms` vs `193 ms`) and on the 20M QuickJS CPU loop (`845 ms` vs `1,774 ms`, because FTLC compiles QuickJS with lighter codegen than clang `-O2`).
- Binary grew from `1.9 MB` at benchmark time to `2.3 MB` after syncing 900 upstream models and hardening the warm RPC daemon.
- `pi-blood` has ported 6,529 upstream Pi unit tests; `pi-c` currently has 438 unit tests and 13 E2E/PTY/stress/conformance suites (including round-trip session parsing by upstream `@earendil-works/pi-coding-agent` and Swarm mode).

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
- API-key and local providers: `google`, `google-vertex` (Express API key and `gcloud` ADC), `opencode`, `opencode-go`, `ollama` (local and cloud), `amazon-bedrock` (pure-C SigV4), `openrouter`, and the rest of the upstream catalog.

## Modes & Shortcuts

| Flag / Key | Purpose |
|---|---|
| `pi-c` / `--tui-mode regular` | Fullscreen TUI or inline REPL |
| `-p` / `--mode json` / `--mode rpc` | One-shot print, JSONL event stream, or warm RPC daemon |
| `Ctrl+L` / `/model` | Fuzzy model picker (1,606 models, 46 providers) |
| `Shift+Tab` / `/thinking` | Cycle reasoning level (`off` to `xhigh`) |
| `/login` / `/logout` | Account OAuth, ACP CLI login, or API keys |
| `/mode` | Switch mode (`default`, `plan`, `review`, `fast`) |
| `/swarm` | Parallel workers in git worktrees with model mixing and shared board |
| `/compact` / `/resume` / `/fork` | Manage v3 JSONL sessions |
| `/rebuild` | Recompile `pi-c` with C extensions and restart in place |

Run `pi-c --help` or type `/hotkeys` inside the TUI for all flags and bindings.

## License

MIT. See [LICENSE](LICENSE). QuickJS-ng in `vendor/quickjs/` is MIT-licensed ([`vendor/quickjs/LICENSE`](vendor/quickjs/LICENSE)).
