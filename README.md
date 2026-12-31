<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/banner-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="assets/banner.png">
    <img alt="pi-c: Native C port of pi compiled with FTLC" src="assets/banner.png" width="100%">
  </picture>
</p>

# pi-c

A native C port of [earendil-works/pi](https://github.com/earendil-works/pi), compiled with [FTLC](https://github.com/rysana-os/ftlc).

It compiles the coding agent into a single 2.4 MB executable: fullscreen TUI, warm `--mode rpc` daemon, upstream Pi v3 JSONL sessions, 1,606 models across 46 providers, MCP client, Swarm mode, and two extension tiers (plain JS via embedded QuickJS-ng, or compile-in C extensions rebuilt in under a second).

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

| Benchmark | pi 1.12.0 | pi-blood 0.1.12 | pi-c 0.1.0 |
|---|---:|---:|---:|
| Binary size | 99 MB | 15 MB | 🏆 **2.4 MB** |
| Print a reply | 486 ms | 18.4 ms | 🏆 **12.4 ms** |
| Peak RAM (print reply) | 62.5 MB | 7.89 MB | 🏆 **1.41 MB** |
| Resume 2,000 messages | 452 ms | 56.0 ms | 🏆 **20.9 ms** |
| 10 reads & 10 edits | 518 ms | 62.8 ms | 🏆 **25.0 ms** |
| Command printing 6.9 MB (RAM) | 93.1 MB | 18.3 MB | 🏆 **2.05 MB** |

<details>
<summary>Full 6-port comparison & caveats</summary>

Speed (ms unless noted, lower is better):

| Benchmark | [pi 1.12.0](https://github.com/earendil-works/pi) | [pi-rust](https://github.com/yannelli/pi-rust) (1.4.7) | [rpi](https://github.com/bigfish1913/pi-rust) (1.5.0) | [pi_agent_rust](https://github.com/Dicklesworthstone/pi_agent_rust) (0.9.0) | [pi-blood](https://github.com/arhen/pi-blood) (0.1.12) | pi-c (0.1.0 / FTLC) |
|---|---:|---:|---:|---:|---:|---:|
| Binary size | 99 MB | 70 MB | 54 MB | 58 MB | 15 MB | 🏆 **2.4 MB** |
| Print a reply | 486 | 43.9 | 266 | 56.1 | 18.4 | 🏆 **12.4** |
| Print a reply (git + rules + 50 skills) | 446 | 50.5 | 264 | 67.6 | 33.2 | 🏆 **14.2** |
| Resume 2,000 messages | 452 | 80.0 | 355 | 793 | 56.0 | 🏆 **20.9** |
| 20 bash calls (1 call/turn) | 592 | 193 | 392 | 1,169 | 🏆 **164** (21 conn) | 191 (1 conn) |
| 10 reads & 10 edits | 518 | 91.3 | 285 | 274 | 62.8 | 🏆 **25.0** |
| Command printing 6.9 MB | 723 | 371 | 499 | 2,784 | 302 | 🏆 **261** |
| Codemode: JS CPU loop (20M) | 2,880 | 1,574 | - | - | 🏆 **779** | 2,599 |
| One HTTPS request (`example.com`) | 1,314 | 🏆 **90.5** | 746 | 102 | 763 | 108* |

Peak memory (MB, lower is better):

| Benchmark | pi 1.12.0 | pi-rust | rpi | pi_agent_rust | pi-blood | pi-c |
|---|---:|---:|---:|---:|---:|---:|
| Print a reply | 62.5 MB | 20.3 MB | 8.47 MB | 22.9 MB | 7.89 MB | 🏆 **1.41 MB** |
| Resume 2,000 messages | 71.6 MB | 41.2 MB | 17.5 MB | 77.4 MB | 29.8 MB | 🏆 **5.05 MB** |
| 10 reads & 10 edits | 65.9 MB | 21.8 MB | 10.8 MB | 23.5 MB | 9.77 MB | 🏆 **1.72 MB** |
| Command printing 6.9 MB | 93.1 MB | 24.6 MB | 10.3 MB | 63.1 MB | 18.3 MB | 🏆 **2.05 MB** |
| Codemode: JS CPU loop | 106 MB | 22.4 MB | - | - | 9.03 MB | 🏆 **1.66 MB** |

Caveats:
- Most rows hit a local HTTP/1.1 mock server (`n=3` rounds). Against real cloud models, inference latency dominates wall time.
- `pi-c` uses native POSIX sockets with keep-alive for `http://` and delegates `https://` to system `curl --http2` (no bundled TLS library). `*` On the HTTPS row, `pi-c` was measured with `PI_OFFLINE` unset so it hit `https://example.com` directly (median 108 ms over 5 runs after warmup, 74.1 to 195.3 ms); `PI_OFFLINE=1` makes `pi-c` refuse external requests locally.
- `pi-blood` beats `pi-c` on 20 sequential 1-per-turn bash calls (`164 ms` vs `191 ms`, 21 connections vs 1) and on the 20M QuickJS CPU loop (`779 ms` vs `2,599 ms`, because FTLC compiles QuickJS with lighter codegen than clang `-O2`). `pi-rust` (`90.5 ms`) and `pi_agent_rust` (`102 ms`) edge out `pi-c` (`108 ms`) on the single HTTPS request.
- Streaming bash capture uses a bounded head/tail ring buffer, dropping peak RAM on the 6.9 MB bash output test from `8.86 MB` down to `2.05 MB`.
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
