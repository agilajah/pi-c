# Starter JS Extensions for pi-c

These plain JavaScript extensions run inside the embedded QuickJS-ng runtime (`export default function (pi)`). Zero overhead unless loaded.

## Load one extension

```sh
pi-c -e examples/extensions/cost_guard.js
pi-c -e examples/extensions/git_review.js
pi-c -e examples/extensions/auto_verify.js
pi-c -e examples/extensions/subagent_map.js
pi-c -e examples/extensions/batch_read.js
pi-c -e examples/extensions/test_guard.js
pi-c -e examples/extensions/project_memory.js
pi-c -e examples/extensions/visual_check.js
```

## Enable automatically

Copy any file into `~/.pi/agent/extensions/` (global) or `.pi/extensions/` (per project).

## Included

- **`cost_guard.js`**: Estimates session USD spend via `pi.getUsage()`, warns at 80%, blocks turns at 100% (`PI_BUDGET_USD` or `/cost limit <usd>`), adds `/cost` and RPC `cost_summary`.
- **`git_review.js`**: Adds readonly tool `git_review_diff`, `/diff [staged]`, and blocks `git commit` calls if added lines contain AWS/API/GitHub/private-key secret patterns.
- **`auto_verify.js`**: Auto-detects `make test`, `cargo test`, `npm test`, or `pytest`, tracks edits, gates `agent_before_settle` and `goal_complete` until tests pass (max 3 retries; `PI_VERIFY_CMD`, `PI_VERIFY_AUTO=0`), and exposes `/verify [cmd | set <cmd> | clear | auto on|off | status]` and `verify_project`.
- **`subagent_map.js`**: Discovers files matching a glob (`git ls-files` with `find` fallback), chunks them across parallel `subagent` workers via `pi.callTool()`, and exposes readonly `subagent_map` and `/map <glob> <prompt>`.
- **`batch_read.js`**: Adds readonly tool `batch_read` that reads up to 32 files in one call via `pi.callTool("read", ...)`, each with optional `offset`/`limit`, returning one `=== <path> (offset=..., limit=...) ===` block per file and marking the whole result an error only if every read failed.
- **`test_guard.js`**: Tracks test outcomes per edit generation (first vs retry outcome), classifies failures (`flaky`, `dependency`, `compile`, `timeout`, `assertion`), suggests a single-test isolation command (`cargo test <name>`, `pytest <nodeid>`, `bun test -t ...`, `go test -run ...`), and flags flipping tests as `[FLAKY]`. Adds `/test-guard [status|reset]` and readonly tool `test_guard_status`.
- **`project_memory.js`**: Persistent per-repo notes in `.pi/memory.md`, auto-injected via `context` hook, with `memory_read` (readonly), `memory_add`, `memory_remove`, and `/memory [list | add <note> | remove <index|match> | clear]`.
- **`visual_check.js`**: Visual capture/inspection using multimodal `tool_result` image blocks (`visual_capture` via `iris` or Noosfera `athena-qa` guidance, readonly `visual_inspect` for existing `.png`/`.jpg`/`.webp`/`.gif` files, and readonly `visual_eval` for comparing up to 4 `before`/`after`/`images[]` frames with an assertions checklist), plus `/visual [status | inspect <path> | eval <p1> [p2 ...] | capture <url>]`. Works alongside MCP servers that return images such as `cua-driver mcp` (`pi-c mcp add cua-driver -- cua-driver mcp`).
