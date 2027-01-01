// Failure isolator, failure classifier, and flaky test detector for pi-c.
// Usage:    pi-c -e examples/extensions/test_guard.js
// Commands: /test-guard [status|reset]
// Tool:     test_guard_status

export default function (pi) {
  let editGen = 0;
  let lastBashCmd = "";
  let tests = Object.create(null);

  function isTestRunnerCmd(cmd) {
    if (!cmd) return false;
    return /(cargo\s+test|bun\s+test|npm\s+test|pnpm\s+test|vitest|jest|pytest|go\s+test|make\s+test)/i.test(cmd);
  }

  function detectRunner(cmd) {
    if (/cargo\s+test/i.test(cmd)) return "cargo";
    if (/pytest/i.test(cmd)) return "pytest";
    if (/go\s+test/i.test(cmd)) return "go";
    if (/bun\s+test/i.test(cmd)) return "bun";
    if (/vitest/i.test(cmd)) return "vitest";
    if (/jest/i.test(cmd)) return "jest";
    if (/make\s+test/i.test(cmd)) return "make";
    return "generic";
  }

  function isolationCmd(runner, name) {
    const clean = String(name || "").trim();
    if (!clean) return "";
    if (runner === "cargo") return `cargo test ${clean}`;
    if (runner === "pytest") return `pytest ${clean}`;
    if (runner === "go") return `go test -run ${clean} ./...`;
    if (runner === "bun") return `bun test -t "${clean}"`;
    if (runner === "vitest") return `npx vitest run -t "${clean}"`;
    if (runner === "jest") return `npx jest -t "${clean}"`;
    return "";
  }

  function classifyFailure(raw, hasFlaky) {
    if (hasFlaky) return "flaky";
    const text = String(raw || "");
    if (/(Cannot find module|ModuleNotFoundError|ERR_MODULE_NOT_FOUND|failed to resolve import|No such package|could not find crate|unresolved import)/i.test(text)) {
      return "dependency";
    }
    if (/(error\[E\d+\]|could not compile|SyntaxError:|TypeError:.*not assignable|TS\d{4}:|undefined reference|undeclared identifier)/i.test(text)) {
      return "compile";
    }
    if (/(timed out|timeout exceeded|still running|DEADLINE_EXCEEDED|ETIMEDOUT)/i.test(text)) {
      return "timeout";
    }
    return "assertion";
  }

  function recordOutcome(name, outcome, category) {
    const key = String(name || "").trim();
    if (!key) return null;
    if (!tests[key]) {
      tests[key] = {
        lastGen: editGen,
        outcomes: { pass: false, fail: false },
        firstOutcome: outcome,
        lastOutcome: outcome,
        retryOutcome: null,
        category: category || (outcome === "fail" ? "assertion" : "ok"),
        flaky: false,
        failStreak: 0
      };
    } else {
      const prev = tests[key];
      prev.retryOutcome = outcome;
      prev.lastOutcome = outcome;
    }
    const rec = tests[key];
    if (rec.lastGen !== editGen) {
      rec.lastGen = editGen;
      rec.outcomes = { pass: false, fail: false };
      rec.firstOutcome = outcome;
      rec.retryOutcome = null;
    }
    rec.outcomes[outcome] = true;
    if (outcome === "fail") {
      rec.failStreak++;
      rec.category = category || rec.category || "assertion";
    } else {
      rec.failStreak = 0;
    }
    if (rec.outcomes.pass && rec.outcomes.fail) {
      rec.flaky = true;
      rec.category = "flaky";
    }
    return rec;
  }

  function extractOutcomes(text) {
    const failed = [];
    const passed = [];
    const seenF = Object.create(null);
    const seenP = Object.create(null);

    function addFail(name) {
      const k = String(name || "").trim();
      if (k && !seenF[k]) { seenF[k] = true; failed.push(k); }
    }
    function addPass(name) {
      const k = String(name || "").trim();
      if (k && !seenP[k]) { seenP[k] = true; passed.push(k); }
    }

    const lines = String(text || "").split(/\r?\n/);
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i].trim();
      let m;
      if ((m = line.match(/^test\s+(\S+)\s+\.\.\.\s+FAILED\b/))) { addFail(m[1]); continue; }
      if ((m = line.match(/^test\s+(\S+)\s+\.\.\.\s+ok\b/))) { addPass(m[1]); continue; }
      if ((m = line.match(/^FAILED\s+(\S+)/))) { addFail(m[1]); continue; }
      if ((m = line.match(/^PASSED\s+(\S+)/))) { addPass(m[1]); continue; }
      if ((m = line.match(/^---\s+FAIL:\s+(\S+)/))) { addFail(m[1]); continue; }
      if ((m = line.match(/^---\s+PASS:\s+(\S+)/))) { addPass(m[1]); continue; }
      if ((m = line.match(/^FAIL\s+(\S+)/))) { addFail(m[1]); continue; }
      if ((m = line.match(/^\(fail\)\s+(.+)$/))) { addFail(m[1]); continue; }
      if ((m = line.match(/^[✗×]\s+(.+)$/))) { addFail(m[1]); continue; }
      if ((m = line.match(/^\(pass\)\s+(.+)$/))) { addPass(m[1]); continue; }
      if ((m = line.match(/^[✓✔]\s+(.+)$/))) { addPass(m[1]); continue; }
    }
    return { failed, passed };
  }

  function formatStatus() {
    const names = Object.keys(tests);
    if (names.length === 0) {
      return `test_guard: editGen=${editGen}, tracked=0, flaky=0`;
    }
    const flakyNames = names.filter((n) => tests[n].flaky);
    const failingNames = names.filter((n) => tests[n].failStreak > 0);
    const lines = [
      `test_guard: editGen=${editGen}, tracked=${names.length}, failing=${failingNames.length}, flaky=${flakyNames.length}`
    ];
    if (flakyNames.length > 0) lines.push(`flaky: ${flakyNames.join(", ")}`);
    if (failingNames.length > 0) {
      const details = failingNames.map((n) => `${n}[${tests[n].category}, first=${tests[n].firstOutcome}, last=${tests[n].lastOutcome}]`);
      lines.push(`failing: ${details.join(", ")}`);
    }
    return lines.join("\n");
  }

  pi.on("tool_call", (ev) => {
    if (!ev || ev.toolName !== "bash") return;
    const args = ev.input || ev.args || {};
    if (args && typeof args.command === "string") {
      lastBashCmd = args.command;
    }
  });

  pi.on("tool_result", (ev) => {
    if (!ev) return;
    if (!ev.isError && (ev.toolName === "write" || ev.toolName === "edit")) {
      editGen++;
      return;
    }
    if (ev.toolName !== "bash") return;
    const cmd = lastBashCmd;
    if (!isTestRunnerCmd(cmd)) return;

    const raw = typeof ev.result === "string"
      ? ev.result
      : (Array.isArray(ev.content) && ev.content[0] && ev.content[0].text ? String(ev.content[0].text) : "");

    const { failed, passed } = extractOutcomes(raw);
    for (let i = 0; i < passed.length; i++) recordOutcome(passed[i], "pass", "ok");

    const baseCategory = classifyFailure(raw, false);
    const flakyFails = [];
    const steadyFails = [];
    for (let i = 0; i < failed.length; i++) {
      const rec = recordOutcome(failed[i], "fail", baseCategory);
      if (rec && rec.flaky) flakyFails.push(failed[i]);
      else steadyFails.push(failed[i]);
    }

    if (failed.length === 0) {
      if (ev.isError && (baseCategory === "dependency" || baseCategory === "compile" || baseCategory === "timeout")) {
        return { result: `${raw}\n\n[test_guard] [${baseCategory}] Fix the ${baseCategory} issue before re-running tests.` };
      }
      return;
    }

    const runner = detectRunner(cmd);
    const notes = [];
    if (flakyFails.length > 0) {
      notes.push(
        `[FLAKY] ${flakyFails.join(", ")} both passed and failed with no file edits in between (editGen=${editGen}). Check timing/async races instead of rewriting unrelated code.`
      );
    }
    if (steadyFails.length > 0) {
      const target = steadyFails[0];
      const iso = isolationCmd(runner, target);
      if (iso) {
        notes.push(
          `[${baseCategory}] Isolate & fix the first failing test before re-running the full suite: \`${iso}\``
        );
      } else {
        notes.push(
          `[${baseCategory}] Isolate & fix '${target}' first before re-running the full suite.`
        );
      }
    }
    if (notes.length === 0) return;
    return { result: `${raw}\n\n[test_guard] ${notes.join(" ")}` };
  });

  pi.registerTool({
    name: "test_guard_status",
    description: "Show tracked test outcomes, failure categories, initial/retry results, and flaky tests detected in this session.",
    parameters: { type: "object", properties: {} },
    execute() {
      return { content: [{ type: "text", text: formatStatus() }] };
    }
  });

  pi.registerCommand("test-guard", {
    description: "Show or reset flaky test / failure isolation tracking (/test-guard [status|reset])",
    handler(args) {
      const sub = String(args || "status").trim().toLowerCase();
      if (sub === "reset") {
        tests = Object.create(null);
        editGen = 0;
        lastBashCmd = "";
        return "test_guard: state reset";
      }
      return formatStatus();
    }
  });
}
