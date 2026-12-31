# `pi-c` Architecture — Core Parity + Two-Tier Plugins

`pi-c` follows one simple rule:

> **Stay 100% compatible with upstream `earendil-works/pi` on the outside, and win by 100x on speed, footprint, daemon reliability, and plugin extensibility on the inside.**

---

## 1. Thin Core (Strict Upstream Parity Contract)

The core stays lean, predictable, and aligned with `earendil-works/pi`:

- **Session format (v3 JSONL):** writes standard v3 entries (`session`, `model_change`, `message`, `toolCall`, `toolResult`, `compaction`, `session_info`, `custom`) with `id` / `parentId` chains and ISO-8601 UTC timestamps, while still reading legacy v1 sessions.
- **Model & provider catalog:** synced directly from installed `@earendil-works/pi-ai` via `make sync-upstream` (`scripts/sync_upstream.py`).
- **Files & config:** `auth.json`, `settings.json`, `AGENTS.md`, `SKILL.md`, `.pi/mcp.json`.
- **Built-in tools:** `read`, `write`, `edit`, `bash`, `grep`, `find`, `ls`.
- **Interfaces:** `--print`, `--mode json`, `--mode rpc`, fullscreen TUI, and inline REPL.
- **Hardened warm daemon:** `SIGPIPE`-safe non-blocking RPC I/O, bounded queues/buffers, mid-stream `abort`/`steer`/`follow_up`, bidirectional `tool_approval_request`, and timeout-guarded subprocesses.

---

## 2. Two-Tier Plugin System

Extra features, workflows, and personal opinions live in plugins rather than bloating core behavior:

### Tier A — Plain JS Extensions (Embedded QuickJS-ng, Upstream-Friendly)
- Zero QuickJS allocation when no `.js` extension files exist.
- Auto-discovers `.js` files from:
  - `~/.pi/agent/extensions/` and `.pi/extensions/` (upstream paths)
  - `~/.pi/js-extensions/` and `.pi/js-extensions/` (legacy paths)
  - Installed package `extensions/` directories and `-e <file.js>`
- Supports upstream factory modules (`export default function (pi) { ... }`), CommonJS (`module.exports = function (pi) { ... }`), and direct scripts.
- Supported API:
  - `pi.on(event, handler)` (returns unsubscribe function): `session_start`, `session_shutdown`, `before_agent_start` (and `before_turn`), `agent_start`, `turn_start`, `turn_end`, `tool_call` (`event.input` + `event.args`), `tool_result` (can rewrite result/content/isError), `agent_end` (and `assistant_done`).
  - `pi.registerTool({ name, description, parameters, readonly, execute })` (supports both 1-arg `execute(params)` and upstream `execute(toolCallId, params, signal, onUpdate, ctx)` returning `{ content: [{ type: "text", text }], isError }`).
  - `pi.registerCommand("name", { description, handler })` (and legacy 1-arg object form).
  - `pi.registerRpcCommand(name, handler)` to expose custom commands over `--mode rpc`.
  - `pi.appendEntry(customType, data)` (persists v3 `custom` entry).
  - `pi.setSessionName`, `pi.getSessionName`, `pi.getThinkingLevel`, `pi.setThinkingLevel`, `pi.notify`.

### Tier B — Compile-in C Extensions (FTLC, Zero Overhead)
- Defined in `include/pi_ext.h` (API v2) using `PI_EXTENSION(slug)`.
- Compiled straight into one ~2.4 MB native binary in < 1 second via `pi rebuild`.
- Supports tools (with opt-in `is_readonly`), slash commands, custom RPC commands (`register_rpc_command`), and lifecycle hooks (`on_session_start`, `on_session_shutdown`, `on_agent_start`, `on_before_turn`, `on_turn_start`, `on_turn_end`, `on_tool_call`, `on_tool_result`, `on_assistant_done`).
- Bundled examples: `ext/safety_guard.c`, `ext/todo_tool.c`, `ext/git_status.c`, `ext/swarm.c` (coordinator + parallel workers in isolated git worktrees, per-worker model/thinking mixing, shared `board.jsonl`, `/swarm`, and 5 RPC controls).

---

## 3. Additive Extras (Never Break Upstream Contracts)

Features unique to `pi-c` are strictly additive:
- **Warm RPC daemon controls:** `set_cwd`, `set_tools`, `set_system_prompt`, `list_models`, `list_providers`, `auth_status`, `load_session`, `list_sessions`, `tool_approval_request`/`tool_approval_response`.
- **Ban-safe ACP route:** `agy-acp` / `gemini-acp` driving official CLIs over JSON-RPC 2.0 stdio.
- **Dual-mode Google Vertex AI:** Express Mode API key AND zero-subprocess `gcloud` ADC.

---

## 4. Staying in Sync with Upstream `pi`

Run:
```bash
make sync-upstream
```
to check installed upstream `@earendil-works/pi-coding-agent` and `@earendil-works/pi-ai` versions, spot new models/providers, and compare ExtensionAPI events against `pi-c`.
