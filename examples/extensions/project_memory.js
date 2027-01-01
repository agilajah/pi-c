// Persistent per-repository memory (.pi/memory.md) for pi-c.
// Usage:    pi-c -e examples/extensions/project_memory.js
// Commands: /memory [list | add <note> | remove <index|match> | clear]
// Tools:    memory_read (readonly), memory_add, memory_remove

export default function (pi) {
  const MAX_ENTRIES = 100;
  const MAX_INJECT_CHARS = 4000;

  function memFile(ctx) {
    const cwd = (ctx && ctx.cwd) ? String(ctx.cwd) : ".";
    return `${cwd}/.pi/memory.md`;
  }

  function readRaw(ctx) {
    const file = memFile(ctx);
    const r = pi.exec("sh", ["-c", 'if [ -f "$1" ]; then cat "$1"; fi', "_", file], { timeout: 3000 });
    if (!r || r.code !== 0) return "";
    return String(r.stdout || "");
  }

  function parseNotes(raw) {
    const notes = [];
    const lines = String(raw || "").split(/\r?\n/);
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i].trim();
      if (!line || line.startsWith("#")) continue;
      if (line.startsWith("- ") || line.startsWith("* ")) {
        const txt = line.slice(2).trim();
        if (txt) notes.push(txt);
      } else {
        notes.push(line);
      }
    }
    return notes;
  }

  function writeNotes(ctx, notes) {
    const file = memFile(ctx);
    const trimmed = notes.slice(0, MAX_ENTRIES);
    const body = trimmed.length > 0
      ? trimmed.map((n) => `- ${n}`).join("\n") + "\n"
      : "";
    const script = 'mkdir -p "$(dirname "$1")" && printf "%s" "$2" > "$1"';
    const r = pi.exec("sh", ["-c", script, "_", file, body], { timeout: 3000 });
    return Boolean(r && r.code === 0);
  }

  function formatNotes(notes) {
    if (notes.length === 0) return "Project memory (.pi/memory.md) is empty.";
    return notes.map((n, i) => `${i + 1}. ${n}`).join("\n");
  }

  function addNote(ctx, note) {
    const clean = String(note || "").replace(/\s+/g, " ").trim();
    if (!clean) return { ok: false, text: "Note text is required." };
    const notes = parseNotes(readRaw(ctx));
    const lower = clean.toLowerCase();
    for (let i = 0; i < notes.length; i++) {
      if (notes[i].toLowerCase() === lower) {
        return { ok: true, text: `Already remembered (#${i + 1}): ${notes[i]}` };
      }
    }
    if (notes.length >= MAX_ENTRIES) {
      return { ok: false, text: `Project memory limit (${MAX_ENTRIES}) reached. Remove old entries first.` };
    }
    notes.push(clean);
    if (!writeNotes(ctx, notes)) {
      return { ok: false, text: `Failed to write ${memFile(ctx)}.` };
    }
    return { ok: true, text: `Saved note #${notes.length} to .pi/memory.md: ${clean}` };
  }

  function removeNote(ctx, spec) {
    const rawSpec = String(spec || "").trim();
    if (!rawSpec) return { ok: false, text: "Specify a 1-based index or substring to remove." };
    const notes = parseNotes(readRaw(ctx));
    if (notes.length === 0) return { ok: false, text: "Project memory is already empty." };

    let removed = null;
    if (/^\d+$/.test(rawSpec)) {
      const idx = parseInt(rawSpec, 10) - 1;
      if (idx < 0 || idx >= notes.length) {
        return { ok: false, text: `Index ${rawSpec} out of range (1..${notes.length}).` };
      }
      removed = notes.splice(idx, 1)[0];
    } else {
      const needle = rawSpec.toLowerCase();
      const idx = notes.findIndex((n) => n.toLowerCase().includes(needle));
      if (idx < 0) {
        return { ok: false, text: `No memory note matched "${rawSpec}".` };
      }
      removed = notes.splice(idx, 1)[0];
    }
    if (!writeNotes(ctx, notes)) {
      return { ok: false, text: `Failed to update ${memFile(ctx)}.` };
    }
    return { ok: true, text: `Removed note: ${removed}` };
  }

  pi.on("context", (_ev, ctx) => {
    const raw = readRaw(ctx);
    const notes = parseNotes(raw);
    if (notes.length === 0) return;
    let body = notes.map((n) => `- ${n}`).join("\n");
    if (body.length > MAX_INJECT_CHARS) {
      body = body.slice(0, MAX_INJECT_CHARS) + "\n- (truncated)";
    }
    return { inject: `# Project Memory (.pi/memory.md)\n${body}` };
  });

  pi.registerTool({
    name: "memory_read",
    description: "Read numbered persistent project memory notes from .pi/memory.md.",
    readonly: true,
    parameters: {
      type: "object",
      properties: {}
    },
    execute(_id, _params, _signal, _onUpdate, ctx) {
      const notes = parseNotes(readRaw(ctx));
      return { content: [{ type: "text", text: formatNotes(notes) }] };
    }
  });

  pi.registerTool({
    name: "memory_add",
    description: "Add a durable project note (convention, build quirk, architecture rule) to .pi/memory.md.",
    parameters: {
      type: "object",
      properties: {
        note: { type: "string", description: "Concise single-sentence note to remember" }
      },
      required: ["note"]
    },
    execute(_id, params, _signal, _onUpdate, ctx) {
      const res = addNote(ctx, params && params.note);
      return { isError: !res.ok, content: [{ type: "text", text: res.text }] };
    }
  });

  pi.registerTool({
    name: "memory_remove",
    description: "Remove a note from .pi/memory.md by 1-based index or substring match.",
    parameters: {
      type: "object",
      properties: {
        index: { type: "number", description: "1-based index of note to remove" },
        match: { type: "string", description: "Substring matching note to remove" }
      }
    },
    execute(_id, params, _signal, _onUpdate, ctx) {
      const spec = (params && params.index !== undefined && params.index !== null)
        ? String(params.index)
        : (params && params.match ? String(params.match) : "");
      const res = removeNote(ctx, spec);
      return { isError: !res.ok, content: [{ type: "text", text: res.text }] };
    }
  });

  pi.registerCommand("memory", {
    description: "Manage repo memory (.pi/memory.md): /memory [list | add <note> | remove <index|match> | clear]",
    handler(args, ctx) {
      const trimmed = String(args || "").trim();
      if (!trimmed || trimmed === "list") {
        const notes = parseNotes(readRaw(ctx));
        return formatNotes(notes);
      }
      if (trimmed === "clear") {
        const ok = writeNotes(ctx, []);
        return ok ? "Cleared .pi/memory.md." : `Failed to clear ${memFile(ctx)}.`;
      }
      if (trimmed.startsWith("add ")) {
        return addNote(ctx, trimmed.slice(4)).text;
      }
      if (trimmed.startsWith("remove ")) {
        return removeNote(ctx, trimmed.slice(7)).text;
      }
      return "Usage: /memory [list | add <note> | remove <index|match> | clear]";
    }
  });
}
