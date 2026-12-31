// Project test detector, verification runner, and auto-verify settle gate for pi-c.
// Usage:    pi-c -e examples/extensions/auto_verify.js
// Commands: /verify [cmd | set <cmd> | clear | auto on|off | status]
// Env:      PI_VERIFY_CMD (override command), PI_VERIFY_AUTO=0|false|off (disable gate)
// Tool:     verify_project

export default function (pi) {
  let dirtyFiles = 0;
  let retries = 0;
  const maxRetries = 3;

  function envStr(key) {
    if (typeof pi.getEnv !== "function") return "";
    const v = pi.getEnv(key);
    return v ? String(v).trim() : "";
  }

  let configuredCmd = envStr("PI_VERIFY_CMD");
  const autoEnv = envStr("PI_VERIFY_AUTO").toLowerCase();
  let autoGate = !(autoEnv === "0" || autoEnv === "false" || autoEnv === "off");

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

  function resolveCommand(customCmd, cwd) {
    const explicit = customCmd ? String(customCmd).trim() : "";
    if (explicit) return explicit;
    if (configuredCmd) return configuredCmd;
    return detectCommand(cwd);
  }

  function runVerify(customCmd, cwd) {
    const cmd = resolveCommand(customCmd, cwd);
    if (!cmd) {
      return {
        ok: false,
        cmd: "",
        text: "Could not detect a test command (looked for Makefile test:, Cargo.toml, package.json, pyproject.toml/pytest.ini). Pass an explicit command."
      };
    }
    const opts = cwd ? { cwd, timeout: 120000 } : { timeout: 120000 };
    const r = pi.exec(cmd, opts);
    const output = ((r.stdout || "") + (r.stderr ? "\n" + r.stderr : "")).trim();
    const clipped = output.length > 8000 ? output.slice(output.length - 8000) : output;
    if (r.code === 0) {
      dirtyFiles = 0;
      retries = 0;
      return { ok: true, cmd, text: `PASS: ${cmd}\n${clipped}` };
    }
    return { ok: false, cmd, text: `FAIL (exit ${r.code}): ${cmd}\n${clipped}` };
  }

  pi.on("session_start", () => {
    dirtyFiles = 0;
    retries = 0;
  });

  pi.on("agent_start", () => {
    retries = 0;
  });

  pi.on("tool_result", (ev) => {
    if (!ev || ev.isError) return;
    if (ev.toolName === "write" || ev.toolName === "edit") {
      dirtyFiles++;
    }
  });

  pi.on("tool_call", (ev, ctx) => {
    if (!autoGate || dirtyFiles <= 0) return;
    if (!ev || ev.toolName !== "goal_complete") return;
    const cwd = ctx && ctx.cwd;
    const cmd = resolveCommand("", cwd);
    if (!cmd) return;
    const res = runVerify(cmd, cwd);
    if (!res.ok) {
      return {
        block: true,
        reason: `Cannot complete goal while verification fails (${cmd}):\n\n${res.text}`
      };
    }
  });

  pi.on("agent_before_settle", (_ev, ctx) => {
    if (!autoGate || dirtyFiles <= 0 || retries >= maxRetries) return;
    const cwd = ctx && ctx.cwd;
    const cmd = resolveCommand("", cwd);
    if (!cmd) return;
    const res = runVerify(cmd, cwd);
    if (res.ok) {
      if (typeof pi.notify === "function") {
        pi.notify("info", `auto_verify passed: ${cmd}`);
      }
      return;
    }
    retries++;
    if (typeof pi.notify === "function") {
      pi.notify("warning", `auto_verify failed (${retries}/${maxRetries}): ${cmd}`);
    }
    return {
      block: true,
      reason: `Auto-verification failed (${cmd}). Fix the errors below before finishing:\n\n${res.text}`
    };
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
    description: "Run or configure project tests (/verify [cmd | set <cmd> | clear | auto on|off | status])",
    handler(args, ctx) {
      const raw = args ? String(args).trim() : "";
      const cwd = ctx && ctx.cwd;

      if (raw === "status") {
        const eff = resolveCommand("", cwd) || "(none detected)";
        return `auto_verify: gate=${autoGate ? "on" : "off"}, cmd=${eff}, override=${configuredCmd || "(none)"}, dirtyFiles=${dirtyFiles}, retries=${retries}/${maxRetries}`;
      }
      if (raw === "clear") {
        configuredCmd = "";
        return "auto_verify: cleared command override (using auto-detection)";
      }
      if (raw.startsWith("set ")) {
        configuredCmd = raw.slice(4).trim();
        return configuredCmd
          ? `auto_verify: command set to '${configuredCmd}'`
          : "auto_verify: cleared command override";
      }
      if (raw === "auto on") {
        autoGate = true;
        return "auto_verify: auto-gate enabled";
      }
      if (raw === "auto off") {
        autoGate = false;
        return "auto_verify: auto-gate disabled";
      }

      const note = dirtyFiles > 0 ? `(after ${dirtyFiles} edit(s))\n` : "";
      return note + runVerify(raw, cwd).text;
    }
  });
}
