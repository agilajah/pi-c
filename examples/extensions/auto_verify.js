// Project test detector and verification runner for pi-c.
// Usage:    pi-c -e examples/extensions/auto_verify.js
// Commands: /verify [custom command]
// Tool:     verify_project

export default function (pi) {
  let dirtyFiles = 0;

  function fileExists(cwd, rel) {
    const r = pi.exec("test", ["-f", rel], cwd ? { cwd, timeout: 2000 } : { timeout: 2000 });
    return Boolean(r && r.code === 0);
  }

  function detectCommand(cwd) {
    if (fileExists(cwd, "Makefile")) {
      const mk = pi.exec("grep", ["-q", "^test:", "Makefile"], cwd ? { cwd, timeout: 2000 } : { timeout: 2000 });
      if (mk && mk.code === 0) return "make test";
    }
    if (fileExists(cwd, "Cargo.toml")) return "cargo test";
    if (fileExists(cwd, "package.json")) {
      const pkg = pi.exec("cat", ["package.json"], cwd ? { cwd, timeout: 2000 } : { timeout: 2000 });
      if (pkg && pkg.code === 0 && pkg.stdout.includes("\"test\"")) return "npm test";
    }
    if (fileExists(cwd, "pyproject.toml") || fileExists(cwd, "pytest.ini")) return "pytest";
    return null;
  }

  function runVerify(customCmd, cwd) {
    const cmd = (customCmd && String(customCmd).trim()) ? String(customCmd).trim() : detectCommand(cwd);
    if (!cmd) {
      return {
        ok: false,
        text: "Could not detect a test command (looked for Makefile test:, Cargo.toml, package.json, pyproject.toml/pytest.ini). Pass an explicit command."
      };
    }
    const opts = cwd ? { cwd, timeout: 120000 } : { timeout: 120000 };
    const r = pi.exec(cmd, opts);
    dirtyFiles = 0;
    const output = ((r.stdout || "") + (r.stderr ? "\n" + r.stderr : "")).trim();
    const clipped = output.length > 8000 ? output.slice(output.length - 8000) : output;
    if (r.code === 0) {
      return { ok: true, text: `PASS: ${cmd}\n${clipped}` };
    }
    return { ok: false, text: `FAIL (exit ${r.code}): ${cmd}\n${clipped}` };
  }

  pi.on("tool_result", (ev) => {
    if (!ev || ev.isError) return;
    if (ev.toolName === "write" || ev.toolName === "edit") {
      dirtyFiles++;
    }
  });

  pi.registerTool({
    name: "verify_project",
    description: "Auto-detect and run the project test suite (make test, cargo test, npm test, pytest) or a custom command.",
    parameters: {
      type: "object",
      properties: {
        command: { type: "string", description: "Optional explicit verification command" }
      }
    },
    execute(_id, params, _signal, _onUpdate, ctx) {
      const customCmd = params && params.command ? String(params.command) : "";
      const res = runVerify(customCmd, ctx && ctx.cwd);
      return { isError: !res.ok, content: [{ type: "text", text: res.text }] };
    }
  });

  pi.registerCommand("verify", {
    description: "Run detected or custom project tests (/verify [cmd])",
    handler(args, ctx) {
      const note = dirtyFiles > 0 ? `(after ${dirtyFiles} edit(s))\n` : "";
      return note + runVerify(args, ctx && ctx.cwd).text;
    }
  });
}
