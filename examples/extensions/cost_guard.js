// Session token and USD budget guard for pi-c.
// Usage:
//   pi-c -e examples/extensions/cost_guard.js
//   PI_BUDGET_USD=2.50 pi-c -e examples/extensions/cost_guard.js
// Commands: /cost, /cost limit <usd>, /cost reset
// RPC:      cost_summary

export default function (pi) {
  let limitUsd = 0;
  let warned80 = false;
  let activeModel = "";
  let offsetInput = 0;
  let offsetOutput = 0;
  let offsetCacheRead = 0;
  let offsetCacheWrite = 0;

  try {
    const r = pi.exec("printenv", ["PI_BUDGET_USD"], { timeout: 2000 });
    if (r && r.code === 0) {
      const parsed = parseFloat((r.stdout || "").trim());
      if (isFinite(parsed) && parsed > 0) limitUsd = parsed;
    }
  } catch (_e) {}

  function pricingPerMillion(model) {
    const m = String(model || "").toLowerCase();
    if (m.includes("opus") || m.includes("o3") || m.includes("o1")) {
      return { input: 15.0, output: 75.0, cacheRead: 1.5, cacheWrite: 18.75 };
    }
    if (m.includes("haiku") || m.includes("flash") || m.includes("mini") || m.includes("lite")) {
      return { input: 0.8, output: 4.0, cacheRead: 0.08, cacheWrite: 1.0 };
    }
    if (m.includes("sonnet") || m.includes("gpt-4o") || m.includes("gpt-5") || m.includes("pro")) {
      return { input: 3.0, output: 15.0, cacheRead: 0.3, cacheWrite: 3.75 };
    }
    return { input: 2.0, output: 8.0, cacheRead: 0.2, cacheWrite: 2.5 };
  }

  function snapshot(ctx) {
    const raw = pi.getUsage ? pi.getUsage() : {
      inputTokens: 0, outputTokens: 0, cacheReadTokens: 0, cacheWriteTokens: 0, totalTokens: 0
    };
    const inputTokens = Math.max(0, (raw.inputTokens || 0) - offsetInput);
    const outputTokens = Math.max(0, (raw.outputTokens || 0) - offsetOutput);
    const cacheReadTokens = Math.max(0, (raw.cacheReadTokens || 0) - offsetCacheRead);
    const cacheWriteTokens = Math.max(0, (raw.cacheWriteTokens || 0) - offsetCacheWrite);
    const model = (ctx && ctx.model) ? ctx.model : activeModel;
    const p = pricingPerMillion(model);
    const estimatedUsd =
      (inputTokens * p.input +
       outputTokens * p.output +
       cacheReadTokens * p.cacheRead +
       cacheWriteTokens * p.cacheWrite) / 1000000;
    return {
      model,
      inputTokens,
      outputTokens,
      cacheReadTokens,
      cacheWriteTokens,
      totalTokens: inputTokens + outputTokens + cacheReadTokens + cacheWriteTokens,
      estimatedUsd: Number(estimatedUsd.toFixed(6)),
      limitUsd
    };
  }

  function formatSummary(s) {
    let out = `Tokens: ${s.totalTokens} (in=${s.inputTokens}, out=${s.outputTokens}, cache_r=${s.cacheReadTokens}, cache_w=${s.cacheWriteTokens})`;
    out += `\nEstimated cost: $${s.estimatedUsd.toFixed(4)}`;
    if (s.model) out += ` (${s.model})`;
    if (s.limitUsd > 0) {
      const pct = (s.estimatedUsd / s.limitUsd) * 100;
      out += `\nBudget: $${s.estimatedUsd.toFixed(4)} / $${s.limitUsd.toFixed(4)} (${pct.toFixed(1)}%)`;
    } else {
      out += "\nBudget: unlimited (set PI_BUDGET_USD or /cost limit <usd>)";
    }
    return out;
  }

  pi.on("model_select", (ev) => {
    if (ev && ev.model) activeModel = ev.model;
  });

  pi.on("turn_end", (_ev, ctx) => {
    if (ctx && ctx.model) activeModel = ctx.model;
    const s = snapshot(ctx);
    if (ctx && ctx.ui && ctx.ui.setStatus) {
      ctx.ui.setStatus("cost", "$" + s.estimatedUsd.toFixed(4));
    }
    if (limitUsd <= 0) return;
    const ratio = s.estimatedUsd / limitUsd;
    if (ratio >= 1.0) {
      pi.notify("error", `Budget reached: $${s.estimatedUsd.toFixed(4)} / $${limitUsd.toFixed(4)}`);
    } else if (ratio >= 0.8 && !warned80) {
      warned80 = true;
      pi.notify("warn", `Budget at ${(ratio * 100).toFixed(0)}%: $${s.estimatedUsd.toFixed(4)} / $${limitUsd.toFixed(4)}`);
    }
  });

  pi.on("before_agent_start", (_ev, ctx) => {
    if (limitUsd <= 0) return;
    const s = snapshot(ctx);
    if (s.estimatedUsd >= limitUsd) {
      return {
        block: true,
        reason: `Session budget limit reached ($${s.estimatedUsd.toFixed(4)} >= $${limitUsd.toFixed(4)}). Run /cost limit <new> or /cost reset.`
      };
    }
  });

  pi.registerCommand("cost", {
    description: "Show session cost estimate or configure budget (/cost [limit <usd>|reset])",
    handler(args, ctx) {
      const text = String(args || "").trim();
      if (text === "reset") {
        const raw = pi.getUsage ? pi.getUsage() : {};
        offsetInput = raw.inputTokens || 0;
        offsetOutput = raw.outputTokens || 0;
        offsetCacheRead = raw.cacheReadTokens || 0;
        offsetCacheWrite = raw.cacheWriteTokens || 0;
        warned80 = false;
        return "Cost counter reset for this session.";
      }
      if (text.startsWith("limit ")) {
        const val = parseFloat(text.slice(6).trim());
        if (!isFinite(val) || val < 0) return "Usage: /cost limit <usd> (use 0 for unlimited)";
        limitUsd = val;
        warned80 = false;
        return val > 0 ? `Budget limit set to $${val.toFixed(4)}` : "Budget limit cleared (unlimited).";
      }
      return formatSummary(snapshot(ctx));
    }
  });

  pi.registerRpcCommand("cost_summary", {
    description: "Return JSON session token usage and estimated USD cost",
    handler(_params, ctx) {
      return JSON.stringify(snapshot(ctx));
    }
  });
}
