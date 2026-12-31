// Glob-based parallel subagent fan-out extension for pi-c.
// Usage:    pi-c -e examples/extensions/subagent_map.js
// Commands: /map <glob> <prompt>
// Tool:     subagent_map (readonly)

export default function (pi) {
  const EXCLUDE_DIRS = [
    ".git/",
    "node_modules/",
    "target/",
    "dist/",
    "build/",
    ".next/",
    "__pycache__/"
  ];

  const BINARY_EXTS = [
    ".png", ".jpg", ".jpeg", ".gif", ".webp", ".ico", ".pdf",
    ".zip", ".tar", ".gz", ".o", ".a", ".so", ".dylib", ".exe",
    ".mp4", ".mov", ".woff", ".woff2", ".ttf", ".pyc"
  ];

  function clampInt(val, def, lo, hi) {
    const n = Number(val);
    if (!Number.isFinite(n) || n <= 0) return def;
    return Math.max(lo, Math.min(hi, Math.floor(n)));
  }

  function isExcludedPath(rel) {
    const norm = rel.replace(/\\/g, "/");
    for (let i = 0; i < EXCLUDE_DIRS.length; i++) {
      const d = EXCLUDE_DIRS[i];
      if (norm.startsWith(d) || norm.includes("/" + d)) return true;
    }
    const lower = norm.toLowerCase();
    for (let i = 0; i < BINARY_EXTS.length; i++) {
      if (lower.endsWith(BINARY_EXTS[i])) return true;
    }
    return false;
  }

  function globToRegex(glob) {
    let re = "^";
    let i = 0;
    while (i < glob.length) {
      const c = glob[i];
      if (c === "*") {
        if (glob[i + 1] === "*") {
          if (glob[i + 2] === "/") {
            re += "(?:.*/)?";
            i += 3;
          } else {
            re += ".*";
            i += 2;
          }
        } else {
          re += "[^/]*";
          i += 1;
        }
      } else if (c === "?") {
        re += "[^/]";
        i += 1;
      } else if ("+.^$|()[]{}\\".includes(c)) {
        re += "\\" + c;
        i += 1;
      } else {
        re += c;
        i += 1;
      }
    }
    re += "$";
    return new RegExp(re);
  }

  function matchGlob(rel, glob) {
    const g = (glob && String(glob).trim()) ? String(glob).trim() : "*";
    const norm = rel.replace(/\\/g, "/").replace(/^\.\//, "");
    if (g === "*" || g === "**" || g === "**/*") return true;
    const rx = globToRegex(g);
    if (g.includes("/")) {
      return rx.test(norm);
    }
    const slash = norm.lastIndexOf("/");
    const base = slash >= 0 ? norm.slice(slash + 1) : norm;
    return rx.test(base) || rx.test(norm);
  }

  function discoverFiles(cwd, targetPath) {
    const tp = (targetPath && String(targetPath).trim()) ? String(targetPath).trim() : ".";
    const opts = cwd ? { cwd, timeout: 10000 } : { timeout: 10000 };
    const gr = pi.exec("git", ["ls-files", "--cached", "--others", "--exclude-standard", "--", tp], opts);
    if (gr && gr.code === 0) {
      return String(gr.stdout || "")
        .split(/\r?\n/)
        .map((s) => s.trim())
        .filter((s) => s && !isExcludedPath(s));
    }

    if (typeof pi.callTool === "function") {
      const fr = pi.callTool("find", { path: tp, pattern: "*" });
      if (fr && !fr.isError && fr.text) {
        return String(fr.text)
          .split(/\r?\n/)
          .map((s) => s.trim().replace(/^\.\//, ""))
          .filter((s) => s && !s.startsWith("find:") && !isExcludedPath(s));
      }
    }
    return [];
  }

  function mapFiles(params, cwd) {
    const prompt = params && params.prompt ? String(params.prompt).trim() : "";
    if (!prompt) {
      return { ok: false, text: "subagent_map requires a non-empty 'prompt'" };
    }

    const glob = (params && params.glob) ? String(params.glob).trim() : "*";
    const targetPath = (params && params.path) ? String(params.path).trim() : ".";
    let fpw = clampInt(params && params.files_per_worker, 1, 1, 10);
    const maxWorkers = clampInt(params && params.max_workers, 32, 1, 128);
    const concurrency = clampInt(params && params.concurrency, 12, 1, 64);
    const maxTurns = clampInt(params && params.max_turns, 6, 1, 30);
    const timeoutMs = clampInt(params && params.timeout_ms, 60000, 1000, 600000);
    const tools = (params && params.tools) ? String(params.tools).trim() : "readonly";
    const thinking = (params && params.thinking) ? String(params.thinking).trim() : "off";
    const provider = (params && params.provider) ? String(params.provider).trim() : "";
    const model = (params && params.model) ? String(params.model).trim() : "";

    let matched = [];
    if (params && Array.isArray(params.files) && params.files.length > 0) {
      matched = params.files
        .map((f) => String(f || "").trim())
        .filter((f) => f && !isExcludedPath(f));
    } else {
      const discovered = discoverFiles(cwd, targetPath);
      const seen = new Set();
      for (let i = 0; i < discovered.length; i++) {
        const f = discovered[i];
        if (!seen.has(f) && matchGlob(f, glob)) {
          seen.add(f);
          matched.push(f);
        }
      }
      matched.sort();
    }

    if (matched.length === 0) {
      return {
        ok: true,
        text: `subagent_map: no files matched glob '${glob}' under '${targetPath}'.`
      };
    }

    if (matched.length > maxWorkers * fpw) {
      const needed = Math.ceil(matched.length / maxWorkers);
      fpw = Math.min(10, Math.max(fpw, needed));
    }
    const maxFiles = maxWorkers * fpw;
    let truncated = 0;
    if (matched.length > maxFiles) {
      truncated = matched.length - maxFiles;
      matched = matched.slice(0, maxFiles);
    }

    const tasks = [];
    for (let i = 0; i < matched.length; i += fpw) {
      const chunk = matched.slice(i, i + fpw);
      const idx = tasks.length + 1;
      tasks.push({
        role: `map-${idx}`,
        task: `Inspect these file(s): ${chunk.join(", ")}\n\nTask: ${prompt}\nBe concise and cite file paths and line numbers.`,
        max_turns: maxTurns
      });
    }

    if (typeof pi.callTool !== "function") {
      return { ok: false, text: "subagent_map requires pi.callTool host support" };
    }

    const payload = {
      tasks,
      tools,
      thinking,
      concurrency,
      timeout_ms: timeoutMs
    };
    if (provider) payload.provider = provider;
    if (model) payload.model = model;

    const res = pi.callTool("subagent", payload);
    let header = `subagent_map: ${matched.length} file(s) across ${tasks.length} worker(s) (glob='${glob}', files_per_worker=${fpw}, concurrency=${concurrency})`;
    if (truncated > 0) {
      header += ` [${truncated} file(s) truncated by max_workers=${maxWorkers}]`;
    }
    return {
      ok: !(res && res.isError),
      text: `${header}\n\n${res && res.text ? res.text : ""}`
    };
  }

  pi.registerTool({
    name: "subagent_map",
    readonly: true,
    description: "Discover files matching a glob and fan out parallel subagents to inspect them in one call.",
    parameters: {
      type: "object",
      properties: {
        prompt: { type: "string", description: "Inspection task for each worker" },
        glob: { type: "string", description: "Glob filter (e.g. '*.rs', 'src/**/*.c')" },
        path: { type: "string", description: "Base directory to scan (default '.')" },
        files: { type: "array", items: { type: "string" }, description: "Explicit file list (skips discovery)" },
        files_per_worker: { type: "integer", description: "Files grouped per worker (1-10, default 1)" },
        max_workers: { type: "integer", description: "Maximum subagent workers (1-128, default 32)" },
        concurrency: { type: "integer", description: "Concurrent worker cap (1-64, default 12)" },
        provider: { type: "string", description: "Optional provider override for workers" },
        model: { type: "string", description: "Optional model override for workers" },
        thinking: { type: "string", description: "Thinking level for workers (default 'off')" },
        tools: { type: "string", description: "Tool profile for workers (default 'readonly')" },
        max_turns: { type: "integer", description: "Max turns per worker (1-30, default 6)" },
        timeout_ms: { type: "integer", description: "Per-worker timeout in ms (1000-600000, default 60000)" }
      },
      required: ["prompt"]
    },
    execute(_id, params, _signal, _onUpdate, ctx) {
      const res = mapFiles(params, ctx && ctx.cwd);
      return { isError: !res.ok, content: [{ type: "text", text: res.text }] };
    }
  });

  pi.registerCommand("map", {
    description: "Fan out readonly subagents across files (/map <glob> <prompt>)",
    handler(args, ctx) {
      const raw = args ? String(args).trim() : "";
      const sp = raw.search(/\s/);
      if (sp <= 0) {
        return "Usage: /map <glob> <prompt>";
      }
      const glob = raw.slice(0, sp).trim();
      const prompt = raw.slice(sp + 1).trim();
      if (!prompt) {
        return "Usage: /map <glob> <prompt>";
      }
      return mapFiles({ glob, prompt }, ctx && ctx.cwd).text;
    }
  });
}
