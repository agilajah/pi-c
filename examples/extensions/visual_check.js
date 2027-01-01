// Visual capture and inspection extension for pi-c (uses multimodal tool_result images).
// Usage:    pi-c -e examples/extensions/visual_check.js
// Commands: /visual [status | inspect <path> | capture <url>]
// Tools:    visual_capture, visual_inspect (readonly)

export default function (pi) {
  function envStr(key) {
    if (typeof pi.getEnv !== "function") return "";
    const v = pi.getEnv(key);
    return v ? String(v).trim() : "";
  }

  function mimeForPath(p) {
    const low = String(p || "").toLowerCase();
    if (low.endsWith(".png")) return "image/png";
    if (low.endsWith(".jpg") || low.endsWith(".jpeg")) return "image/jpeg";
    if (low.endsWith(".webp")) return "image/webp";
    if (low.endsWith(".gif")) return "image/gif";
    return null;
  }

  function absPath(path, ctx) {
    const raw = String(path || "").trim();
    if (!raw) return "";
    if (raw.startsWith("/")) return raw;
    const cwd = (ctx && ctx.cwd) ? String(ctx.cwd) : "";
    return cwd ? `${cwd}/${raw}` : raw;
  }

  function hasIris() {
    const r = pi.exec("sh", ["-c", "command -v iris >/dev/null 2>&1"], { timeout: 2000 });
    return Boolean(r && r.code === 0);
  }

  function noosferaScriptPath() {
    const home = envStr("HOME");
    if (!home) return "";
    const p = `${home}/.gemini/config/skills/noosfera-cloud/scripts/nc.ts`;
    const r = pi.exec("test", ["-f", p], { timeout: 2000 });
    return (r && r.code === 0) ? p : "";
  }

  function inspectImage(path, note, ctx) {
    const full = absPath(path, ctx);
    if (!full) {
      return { isError: true, content: [{ type: "text", text: "Image path is required." }] };
    }
    const mime = mimeForPath(full);
    if (!mime) {
      return {
        isError: true,
        content: [{ type: "text", text: `Unsupported image extension for "${full}" (expected .png, .jpg, .jpeg, .webp, or .gif).` }]
      };
    }
    const exists = pi.exec("test", ["-f", full], { timeout: 2000 });
    if (!exists || exists.code !== 0) {
      return { isError: true, content: [{ type: "text", text: `Image file not found: ${full}` }] };
    }
    const label = note ? ` (${String(note).trim()})` : "";
    return {
      content: [
        { type: "text", text: `Visual inspect: ${full}${label}` },
        { type: "image", path: full, mimeType: mime }
      ]
    };
  }

  function viewportDims(vp) {
    const v = String(vp || "").trim().toLowerCase();
    if (!v || v === "desktop") return "1280x800";
    if (v === "tablet") return "768x1024";
    if (v === "mobile") return "390x844";
    if (/^\d+x\d+$/.test(v)) return v;
    return "";
  }

  function captureUrl(params, ctx) {
    const url = params && params.url ? String(params.url).trim() : "";
    if (!url || !/^(https?|file):\/\//i.test(url)) {
      return {
        isError: true,
        content: [{ type: "text", text: "visual_capture requires a valid http://, https://, or file:// URL." }]
      };
    }
    const engine = (params && params.engine ? String(params.engine).trim().toLowerCase() : "auto") || "auto";
    const outPath = (params && params.out_path)
      ? absPath(params.out_path, ctx)
      : `/tmp/pi_vis_${Date.now()}.png`;
    const vp = viewportDims(params && params.viewport);
    const dark = Boolean(params && params.dark);
    const selector = params && params.selector ? String(params.selector).trim() : "";

    const irisOk = hasIris();
    const ncPath = noosferaScriptPath();

    if ((engine === "auto" || engine === "iris") && irisOk) {
      const args = ["capture", url, "--out", outPath];
      if (vp) { args.push("--viewport", vp); }
      if (dark) { args.push("--dark"); }
      if (selector) { args.push("--selector", selector); }
      const r = pi.exec("iris", args, { timeout: 60000 });
      const check = pi.exec("test", ["-f", outPath], { timeout: 2000 });
      if (r && r.code === 0 && check && check.code === 0) {
        const mime = mimeForPath(outPath) || "image/png";
        return {
          content: [
            { type: "text", text: `Captured ${url} via iris -> ${outPath}` },
            { type: "image", path: outPath, mimeType: mime }
          ]
        };
      }
      const detail = ((r && r.stderr) || (r && r.stdout) || "iris exited without creating image").trim();
      return { isError: true, content: [{ type: "text", text: `iris capture failed: ${detail}` }] };
    }

    if (engine === "noosfera" || (engine === "auto" && !irisOk && ncPath)) {
      if (!ncPath) {
        return {
          isError: true,
          content: [{ type: "text", text: "Noosfera Cloud helper (nc.ts) not found. Install iris or configure cua-driver mcp, or inspect an existing image with visual_inspect." }]
        };
      }
      const note = [
        "No local `iris` binary found; Noosfera Cloud `athena-qa` is available via:",
        `bun "${ncPath}" run --template athena-qa --no-vault -- ...`,
        "After saving a PNG screenshot, call `visual_inspect` with its path to view it directly.",
        "Alternatively, install `iris` or add `cua-driver mcp` (`pi-c mcp add cua-driver -- cua-driver mcp`)."
      ].join("\n");
      return { isError: true, content: [{ type: "text", text: note }] };
    }

    return {
      isError: true,
      content: [{
        type: "text",
        text: "No local visual capture tool found. Install `iris`, add `cua-driver mcp` (`pi-c mcp add cua-driver -- cua-driver mcp`), or pass an existing screenshot to `visual_inspect`."
      }]
    };
  }

  pi.registerTool({
    name: "visual_inspect",
    description: "Inspect a local image/screenshot file (.png/.jpg/.webp/.gif) by returning it inline for vision models.",
    readonly: true,
    parameters: {
      type: "object",
      properties: {
        path: { type: "string", description: "Absolute or repo-relative path to image file" },
        note: { type: "string", description: "Optional caption or check label" }
      },
      required: ["path"]
    },
    execute(_id, params, _signal, _onUpdate, ctx) {
      return inspectImage(params && params.path, params && params.note, ctx);
    }
  });

  pi.registerTool({
    name: "visual_capture",
    description: "Capture a screenshot of a URL via iris (or suggest Noosfera athena-qa / cua-driver mcp) and return it inline.",
    parameters: {
      type: "object",
      properties: {
        url: { type: "string", description: "Target http://, https://, or file:// URL" },
        viewport: { type: "string", description: "desktop, tablet, mobile, or WxH" },
        dark: { type: "boolean", description: "Capture in dark mode if supported" },
        selector: { type: "string", description: "Optional CSS selector to crop" },
        out_path: { type: "string", description: "Optional output PNG path" },
        engine: { type: "string", description: "auto, iris, or noosfera" }
      },
      required: ["url"]
    },
    execute(_id, params, _signal, _onUpdate, ctx) {
      return captureUrl(params, ctx);
    }
  });

  pi.registerCommand("visual", {
    description: "Visual check helpers: /visual [status | inspect <path> | capture <url>]",
    handler(args, ctx) {
      const trimmed = String(args || "").trim();
      if (!trimmed || trimmed === "status") {
        const irisOk = hasIris();
        const nc = noosferaScriptPath();
        return [
          `visual_check: iris=${irisOk ? "available" : "missing"}, noosfera_nc=${nc ? "available" : "missing"}`,
          "Tools: visual_capture, visual_inspect (returns multimodal image blocks).",
          "Desktop/GUI capture option: pi-c mcp add cua-driver -- cua-driver mcp"
        ].join("\n");
      }
      if (trimmed.startsWith("inspect ")) {
        const res = inspectImage(trimmed.slice(8), "command", ctx);
        return res.content.map((c) => c.type === "image" ? `[pi-image:${c.mimeType}:${c.path}]` : c.text).join("\n");
      }
      if (trimmed.startsWith("capture ")) {
        const res = captureUrl({ url: trimmed.slice(8) }, ctx);
        return res.content.map((c) => c.type === "image" ? `[pi-image:${c.mimeType}:${c.path}]` : c.text).join("\n");
      }
      return "Usage: /visual [status | inspect <path> | capture <url>]";
    }
  });
}
