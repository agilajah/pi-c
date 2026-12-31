// Git diff summary and commit secret-leak guard for pi-c.
// Usage:    pi-c -e examples/extensions/git_review.js
// Commands: /diff
// Tool:     git_review_diff (readonly)

export default function (pi) {
  const SECRET_PATTERNS = [
    { name: "AWS Access Key", re: /AKIA[0-9A-Z]{16}/ },
    { name: "API Secret Key (sk-)", re: /\bsk-[A-Za-z0-9_-]{20,}/ },
    { name: "GitHub Token (ghp_)", re: /\bghp_[A-Za-z0-9]{20,}/ },
    { name: "Private Key Block", re: /-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----/ }
  ];

  function scanAddedLines(diffText) {
    const findings = [];
    const lines = String(diffText || "").split(/\r?\n/);
    let currentFile = "";
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i];
      if (line.startsWith("+++ b/")) {
        currentFile = line.slice(6);
        continue;
      }
      if (!line.startsWith("+") || line.startsWith("+++")) continue;
      for (let k = 0; k < SECRET_PATTERNS.length; k++) {
        const pat = SECRET_PATTERNS[k];
        if (pat.re.test(line)) {
          findings.push(`${pat.name} in ${currentFile || "diff"}`);
        }
      }
    }
    return findings;
  }

  function runDiff(staged, cwd) {
    const args = staged ? ["diff", "--cached"] : ["diff"];
    const statArgs = staged ? ["diff", "--cached", "--stat"] : ["diff", "--stat"];
    const opts = cwd ? { cwd, timeout: 10000 } : { timeout: 10000 };
    const statRes = pi.exec("git", statArgs, opts);
    const diffRes = pi.exec("git", args, opts);
    if (diffRes.code !== 0) {
      return { ok: false, error: (diffRes.stderr || "git diff failed").trim() };
    }
    const findings = scanAddedLines(diffRes.stdout);
    return {
      ok: true,
      stat: (statRes.stdout || "").trim(),
      diff: (diffRes.stdout || "").trim(),
      findings
    };
  }

  pi.on("tool_call", (ev, ctx) => {
    if (!ev || ev.toolName !== "bash") return;
    const cmd = (ev.input && ev.input.command) ? String(ev.input.command) : "";
    if (!/\bgit\b[\s\S]*\bcommit\b/.test(cmd)) return;

    let diffCwd = ctx && ctx.cwd;
    const cm = cmd.match(/\bgit\s+(?:.*?\s)?-C\s+(?:"([^"]+)"|'([^']+)'|(\S+))/);
    if (cm) {
      const dir = cm[1] || cm[2] || cm[3];
      if (dir) {
        if (dir.startsWith("/") || !diffCwd) {
          diffCwd = dir;
        } else {
          diffCwd = diffCwd.replace(/\/+$/, "") + "/" + dir;
        }
      }
    }

    const r = runDiff(true, diffCwd);
    if (r.ok && r.findings.length > 0) {
      return {
        block: true,
        reason: `Blocked git commit: potential secret(s) detected in staged diff (${r.findings.join(", ")}). Remove secrets before committing.`
      };
    }
  });

  pi.registerTool({
    name: "git_review_diff",
    description: "Inspect git diff summary and scan added lines for accidental leaked secrets.",
    readonly: true,
    parameters: {
      type: "object",
      properties: {
        staged: { type: "boolean", description: "Inspect staged diff instead of working tree" }
      }
    },
    execute(_id, params, _signal, _onUpdate, ctx) {
      const staged = Boolean(params && params.staged);
      const r = runDiff(staged, ctx && ctx.cwd);
      if (!r.ok) {
        return { isError: true, content: [{ type: "text", text: r.error }] };
      }
      const parts = [];
      parts.push(staged ? "Staged diff summary:" : "Working tree diff summary:");
      parts.push(r.stat || "(no changes)");
      if (r.findings.length > 0) {
        parts.push("");
        parts.push("WARNING - Potential secrets found:");
        for (const f of r.findings) parts.push(`- ${f}`);
      } else {
        parts.push("\nSecret scan: clean");
      }
      return { content: [{ type: "text", text: parts.join("\n") }] };
    }
  });

  pi.registerCommand("diff", {
    description: "Show git diff summary and secret scan (/diff [staged])",
    handler(args, ctx) {
      const staged = String(args || "").trim() === "staged";
      const r = runDiff(staged, ctx && ctx.cwd);
      if (!r.ok) return r.error;
      let out = (staged ? "Staged diff:\n" : "Working tree diff:\n") + (r.stat || "(no changes)");
      if (r.findings.length > 0) {
        out += "\nWARNING - Potential secrets found:\n- " + r.findings.join("\n- ");
      } else {
        out += "\nSecret scan: clean";
      }
      return out;
    }
  });
}
