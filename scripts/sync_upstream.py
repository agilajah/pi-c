#!/usr/bin/env python3
"""Compare pi-c against the locally installed upstream @earendil-works/pi package.

Read-only by default. Prints:
- Installed upstream pi & pi-ai versions
- Provider/model parity diff vs src/upstream_catalog.inc
- ExtensionAPI event parity vs src/codemode.c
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
    # .../node_modules/@earendil-works/pi-coding-agent/dist/bundle/cli.js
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


def parse_pic_catalog(inc_path: Path) -> set[tuple[str, str]]:
    if not inc_path.exists():
        return set()
    text = inc_path.read_text(encoding="utf-8", errors="ignore")
    return set(re.findall(r'\{\s*"([^"]+)"\s*,\s*"([^"]+)"', text))


def fetch_upstream_models(pi_ai_pkg: Path) -> tuple[str, set[tuple[str, str]]]:
    pkg = json.loads((pi_ai_pkg / "package.json").read_text(encoding="utf-8"))
    ver = pkg.get("version", "unknown")
    models_js = pi_ai_pkg / "dist" / "models.js"
    gen_js = pi_ai_pkg / "dist" / "models.generated.js"
    target = models_js if models_js.exists() else gen_js
    if not target.exists():
        return ver, set()
    js = (
        f'import({json.dumps(str(models_js))}).then(async m => {{'
        'const out = [];'
        'if (m.getProviders && m.getModels) {'
        '  for (const p of m.getProviders()) {'
        '    for (const x of (m.getModels(p) || [])) out.push([p, x.id]);'
        '  }'
        '}'
        f'if (out.length === 0 && {json.dumps(gen_js.exists())}) {{'
        f'  const g = await import({json.dumps(str(gen_js))});'
        '  const tbl = g.MODELS || g.default || {};'
        '  for (const [p, models] of Object.entries(tbl)) {'
        '    if (models && typeof models === "object") {'
        '      for (const id of Object.keys(models)) out.push([p, id]);'
        '    }'
        '  }'
        '}'
        'console.log(JSON.stringify(out));'
        '}).catch(() => console.log("[]"));'
    )
    try:
        r = subprocess.run(["node", "--input-type=module", "-e", js], capture_output=True, text=True, timeout=15)
        if r.returncode == 0 and r.stdout.strip():
            pairs = json.loads(r.stdout.strip().splitlines()[-1])
            return ver, {(a, b) for a, b in pairs}
    except Exception:
        pass
    return ver, set()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--pi-root", help="Path to @earendil-works/pi-coding-agent package")
    args = ap.parse_args()

    repo = Path(__file__).resolve().parent.parent
    pi_root = locate_pi_root(args.pi_root)
    if not pi_root:
        print("Upstream @earendil-works/pi-coding-agent not found on PATH (pass --pi-root).")
        return 1

    pkg = json.loads((pi_root / "package.json").read_text(encoding="utf-8"))
    print(f"Upstream pi-coding-agent: v{pkg.get('version', 'unknown')} ({pi_root})")

    # Locate sibling @earendil-works/pi-ai
    ai_candidates = [
        pi_root / "node_modules" / "@earendil-works" / "pi-ai",
        pi_root.parent / "pi-ai",
    ]
    pi_ai = next((c for c in ai_candidates if (c / "package.json").exists()), None)
    if pi_ai:
        ai_ver, up_models = fetch_upstream_models(pi_ai)
        pic_models = parse_pic_catalog(repo / "src" / "upstream_catalog.inc")
        missing = sorted(up_models - pic_models)
        up_provs = {p for p, _ in up_models}
        pic_provs = {p for p, _ in pic_models}
        missing_provs = sorted(up_provs - pic_provs)
        print(f"Upstream pi-ai:           v{ai_ver} ({len(up_models)} models across {len(up_provs)} providers)")
        print(f"pi-c upstream_catalog:    {len(pic_models)} entries across {len(pic_provs)} providers")
        if missing_provs:
            print(f"New upstream providers:   {', '.join(missing_provs)}")
        if missing:
            sample = ", ".join(f"{p}/{m}" for p, m in missing[:10])
            more = f" (+{len(missing) - 10} more)" if len(missing) > 10 else ""
            print(f"Models not in inc ({len(missing)}): {sample}{more}")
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
