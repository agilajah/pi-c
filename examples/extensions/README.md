# Starter JS Extensions for pi-c

These plain JavaScript extensions run inside the embedded QuickJS-ng runtime (`export default function (pi)`). Zero overhead unless loaded.

## Load one extension

```sh
pi-c -e examples/extensions/cost_guard.js
pi-c -e examples/extensions/git_review.js
pi-c -e examples/extensions/auto_verify.js
```

## Enable automatically

Copy any file into `~/.pi/agent/extensions/` (global) or `.pi/extensions/` (per project).

## Included

- **`cost_guard.js`**: Estimates session USD spend via `pi.getUsage()`, warns at 80%, blocks turns at 100% (`PI_BUDGET_USD` or `/cost limit <usd>`), adds `/cost` and RPC `cost_summary`.
- **`git_review.js`**: Adds readonly tool `git_review_diff`, `/diff [staged]`, and blocks `git commit` calls if added lines contain AWS/API/GitHub/private-key secret patterns.
- **`auto_verify.js`**: Auto-detects `make test`, `cargo test`, `npm test`, or `pytest`, tracks edits, and exposes `/verify [cmd]` and `verify_project`.
