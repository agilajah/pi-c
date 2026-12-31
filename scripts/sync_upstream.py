#!/usr/bin/env python3
"""Compare (and optionally sync with --write) pi-c against installed @earendil-works/pi.

Read-only by default. Prints:
- Installed upstream pi & pi-ai versions
- Provider/model parity diff vs src/upstream_catalog.inc
- ExtensionAPI event parity vs src/codemode.c
With --write: merges missing models from @earendil-works/pi-ai into src/upstream_catalog.inc
(preserving existing curated entries & aliases, skipping duplicate (provider, id) entries).
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path


def locate_pi_root(explicit: str | None) -> Path | None:
    if explicit:
        p = Path(explicit).expanduser().resolve()
        return p if p.exists() else None
    pi_bin = shutil.which("pi")
    if not pi_bin:
        return None
    real = Path(os.path.realpath(pi_bin))
    for parent in real.parents:
        if (parent / "package.json").exists() and (parent / "dist" / "core" / "extensions" / "types.d.ts").exists():
            return parent
    return None


def parse_upstream_events(types_path: Path) -> list[str]:
    text = types_path.read_text(encoding="utf-8", errors="ignore")
    events = re.findall(r'on\(event:\s*"([^"]+)"', text)
    return sorted(set(events))


def parse_pic_events(codemode_path: Path) -> set[str]:
    text = codemode_path.read_text(encoding="utf-8", errors="ignore")
    found = set(re.findall(r'fire_simple_event\([^,]+,\s*"([^"]+)"', text))
    found |= set(re.findall(r'strcmp\([^,]+,\s*"([a-z][a-z0-9_]+)"\)\s*[!=]=\s*0', text))
    return found


def parse_pic_catalog_keys(inc_path: Path) -> set[tuple[str, str]]:
    if not inc_path.exists():
        return set()
    text = inc_path.read_text(encoding="utf-8", errors="ignore")
    return set(re.findall(r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"', text))


def fetch_upstream_models_full(pi_ai_pkg: Path) -> tuple[str, list[dict]]:
    pkg = json.loads((pi_ai_pkg / "package.json").read_text(encoding="utf-8"))
    ver = pkg.get("version", "unknown")
    models_js = pi_ai_pkg / "dist" / "models.js"
    gen_js = pi_ai_pkg / "dist" / "models.generated.js"
    target = models_js if models_js.exists() else gen_js
    if not target.exists():
        return ver, []
    js = (
        f'import({json.dumps(str(models_js))}).then(async m => {{'
        'const out = [];'
        'if (m.getProviders && m.getModels) {'
        '  for (const p of m.getProviders()) {'
        '    for (const x of (m.getModels(p) || [])) out.push(x);'
        '  }'
        '}'
        f'if (out.length === 0 && {json.dumps(gen_js.exists())}) {{'
        f'  const g = await import({json.dumps(str(gen_js))});'
        '  const tbl = g.MODELS || g.default || {};'
        '  for (const [p, models] of Object.entries(tbl)) {'
        '    if (models && typeof models === "object") {'
        '      for (const [id, x] of Object.entries(models)) {'
        '        out.push({ ...(x || {}), provider: (x && x.provider) || p, id: (x && x.id) || id });'
        '      }'
        '    }'
        '  }'
        '}'
        'console.log(JSON.stringify(out));'
        '}).catch(() => console.log("[]"));'
    )
    try:
        r = subprocess.run(["node", "--input-type=module", "-e", js], capture_output=True, text=True, timeout=20)
        if r.returncode == 0 and r.stdout.strip():
            items = json.loads(r.stdout.strip().splitlines()[-1])
            return ver, items if isinstance(items, list) else []
    except Exception:
        pass
    return ver, []


def map_api_to_wire(api: str, provider: str) -> str:
    a = (api or "").lower()
    p = (provider or "").lower()
    if "anthropic" in a:
        return "PI_WIRE_ANTHROPIC"
    if "google" in a or "gemini" in a or "vertex" in a:
        return "PI_WIRE_GOOGLE"
    if "bedrock" in a:
        return "PI_WIRE_BEDROCK"
    if "responses" in a or p == "openai-codex":
        return "PI_WIRE_OPENAI_RESPONSES"
    return "PI_WIRE_OPENAI"


def c_str(val: str) -> str:
    s = str(val).replace("\\", "\\\\").replace('"', '\\"').replace("\n", " ").replace("\r", " ")
    return f'"{s}"'


def format_model_row(m: dict) -> str:
    prov = m.get("provider") or ""
    mid = m.get("id") or ""
    wire = map_api_to_wire(m.get("api", ""), prov)
    ctx = int(m.get("contextWindow") or 128000)
    max_out = int(m.get("maxTokens") or 16384)
    if ctx <= 0:
        ctx = 128000
    if max_out <= 0:
        max_out = 16384
    reasoning = "true" if m.get("reasoning") else "false"
    cost = m.get("cost") or {}
    in_c = float(cost.get("input") or 0.0)
    out_c = float(cost.get("output") or 0.0)
    base_url = m.get("baseUrl") or ""
    base_expr = c_str(base_url) if base_url else "NULL"
    return f"    {{ {c_str(prov)}, {c_str(mid)}, NULL, {wire}, {ctx}, {max_out}, {reasoning}, {in_c:.4f}, {out_c:.4f}, {base_expr} }},"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--pi-root", help="Path to @earendil-works/pi-coding-agent package")
    ap.add_argument("--write", action="store_true", help="Merge missing upstream models into src/upstream_catalog.inc")
    args = ap.parse_args()

    repo = Path(__file__).resolve().parent.parent
    pi_root = locate_pi_root(args.pi_root)
    if not pi_root:
        print("Upstream @earendil-works/pi-coding-agent not found on PATH (pass --pi-root).")
        return 1

    pkg = json.loads((pi_root / "package.json").read_text(encoding="utf-8"))
    print(f"Upstream pi-coding-agent: v{pkg.get('version', 'unknown')} ({pi_root})")

    ai_candidates = [
        pi_root / "node_modules" / "@earendil-works" / "pi-ai",
        pi_root.parent / "pi-ai",
    ]
    pi_ai = next((c for c in ai_candidates if (c / "package.json").exists()), None)
    inc_path = repo / "src" / "upstream_catalog.inc"
    if pi_ai:
        ai_ver, up_items = fetch_upstream_models_full(pi_ai)
        up_map: dict[tuple[str, str], dict] = {}
        for x in up_items:
            p = x.get("provider") or ""
            mid = x.get("id") or ""
            if not p or not mid:
                continue
            # Skip non-chat image/classifier models
            mtype = x.get("type", "chat")
            if mtype not in ("chat", None, ""):
                continue
            up_map[(p, mid)] = x

        pic_keys = parse_pic_catalog_keys(inc_path)
        missing_keys = sorted(set(up_map.keys()) - pic_keys)
        up_provs = {p for p, _ in up_map.keys()}
        pic_provs = {p for p, _ in pic_keys}
        missing_provs = sorted(up_provs - pic_provs)

        if args.write and missing_keys:
            existing_lines = inc_path.read_text(encoding="utf-8").splitlines()
            new_rows = [format_model_row(up_map[k]) for k in missing_keys]
            merged = existing_lines + new_rows
            inc_path.write_text("\n".join(merged) + "\n", encoding="utf-8")
            print(f"Merged {len(new_rows)} new upstream models into {inc_path.name}!")
            pic_keys = parse_pic_catalog_keys(inc_path)
            missing_keys = sorted(set(up_map.keys()) - pic_keys)
            pic_provs = {p for p, _ in pic_keys}
            missing_provs = sorted(up_provs - pic_provs)

        print(f"Upstream pi-ai:           v{ai_ver} ({len(up_map)} models across {len(up_provs)} providers)")
        print(f"pi-c upstream_catalog:    {len(pic_keys)} entries across {len(pic_provs)} providers")
        if missing_provs:
            print(f"New upstream providers:   {', '.join(missing_provs)}")
        if missing_keys:
            sample = ", ".join(f"{p}/{m}" for p, m in missing_keys[:10])
            more = f" (+{len(missing_keys) - 10} more)" if len(missing_keys) > 10 else ""
            print(f"Models not in inc ({len(missing_keys)}): {sample}{more}")
        else:
            print("Models:                   in sync!")
    else:
        print("Upstream pi-ai:           not found alongside pi-coding-agent")

    types_path = pi_root / "dist" / "core" / "extensions" / "types.d.ts"
    up_events = parse_upstream_events(types_path)
    pic_events = parse_pic_events(repo / "src" / "codemode.c")
    matched = [e for e in up_events if e in pic_events]
    remaining = [e for e in up_events if e not in pic_events]
    print(f"\nExtensionAPI events:      {len(matched)}/{len(up_events)} supported in QuickJS")
    print(f"Supported:                {', '.join(matched)}")
    if remaining:
        print(f"Not yet wired:            {', '.join(remaining)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
