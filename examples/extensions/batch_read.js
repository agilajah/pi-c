// Batched multi-file read extension for pi-c.
// Usage:    pi-c -e examples/extensions/batch_read.js
// Tool:     batch_read (readonly)

export default function (pi) {
  const MAX_READS = 32;

  function positiveInt(val) {
    const n = Number(val);
    if (!Number.isFinite(n) || n <= 0) return null;
    return Math.floor(n);
  }

  function formatHeader(path, offset, limit) {
    const bits = [];
    if (offset !== null) bits.push(`offset=${offset}`);
    if (limit !== null) bits.push(`limit=${limit}`);
    const suffix = bits.length > 0 ? ` (${bits.join(", ")})` : "";
    return `=== ${path}${suffix} ===`;
  }

  function runReads(params) {
    const reads = params && params.reads;
    if (!Array.isArray(reads) || reads.length === 0) {
      return { ok: false, text: "batch_read requires a non-empty 'reads' array" };
    }
    if (typeof pi.callTool !== "function") {
      return { ok: false, text: "batch_read requires pi.callTool host support" };
    }

    const capped = reads.length > MAX_READS;
    const specs = reads.slice(0, MAX_READS);
    const blocks = [];
    let failed = 0;

    for (let i = 0; i < specs.length; i++) {
      const spec = specs[i] && typeof specs[i] === "object" ? specs[i] : {};
      const path = spec.path === undefined || spec.path === null ? "" : String(spec.path).trim();
      const offset = positiveInt(spec.offset);
      const limit = positiveInt(spec.limit);

      if (!path) {
        failed++;
        blocks.push(`=== (missing path) ===\n(error) read spec requires a non-empty 'path'`);
        continue;
      }

      const args = { path };
      if (offset !== null) args.offset = offset;
      if (limit !== null) args.limit = limit;

      const r = pi.callTool("read", args);
      const isErr = Boolean(r && r.isError);
      if (isErr) failed++;
      const body = r && r.text !== undefined && r.text !== null ? String(r.text) : "";
      const header = formatHeader(path, offset, limit);
      blocks.push(`${header}\n${isErr ? "(error) " : ""}${body}`);
    }

    const allFailed = failed === specs.length;
    const text = blocks.join("\n\n");
    if (capped) {
      return {
        ok: !allFailed,
        text: `${text}\n\n[batch_read: ${reads.length - MAX_READS} extra read spec(s) ignored (max ${MAX_READS})]`
      };
    }
    return { ok: !allFailed, text };
  }

  pi.registerTool({
    name: "batch_read",
    readonly: true,
    description: "Read up to 32 files (with optional offset/limit) in a single call instead of one read per file.",
    parameters: {
      type: "object",
      properties: {
        reads: {
          type: "array",
          description: "Up to 32 file read specs",
          items: {
            type: "object",
            properties: {
              path: { type: "string" },
              offset: { type: "integer" },
              limit: { type: "integer" }
            },
            required: ["path"]
          }
        }
      },
      required: ["reads"]
    },
    execute(_id, params, _signal, _onUpdate, _ctx) {
      const res = runReads(params);
      return { isError: !res.ok, content: [{ type: "text", text: res.text }] };
    }
  });
}
