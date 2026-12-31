#!/usr/bin/env python3
"""Sync pi-c's compiled-in model catalog from https://models.dev/api.json."""

import argparse
import json
import sys
import urllib.request

PROVIDERS = [
    ("anthropic",    "PI_WIRE_ANTHROPIC", "https://api.anthropic.com"),
    ("openai",       "PI_WIRE_OPENAI",    "https://api.openai.com/v1"),
    ("google",       "PI_WIRE_GOOGLE",    "https://generativelanguage.googleapis.com"),
    ("xai",          "PI_WIRE_OPENAI",    "https://api.x.ai/v1"),
    ("deepseek",     "PI_WIRE_OPENAI",    "https://api.deepseek.com/v1"),
    ("groq",         "PI_WIRE_OPENAI",    "https://api.groq.com/openai/v1"),
    ("mistral",      "PI_WIRE_OPENAI",    "https://api.mistral.ai/v1"),
    ("cerebras",     "PI_WIRE_OPENAI",    "https://api.cerebras.ai/v1"),
    ("moonshotai",   "PI_WIRE_OPENAI",    "https://api.moonshot.ai/v1"),
    ("zhipuai",      "PI_WIRE_OPENAI",    "https://open.bigmodel.cn/api/paas/v4"),
    ("alibaba",      "PI_WIRE_OPENAI",    "https://dashscope-intl.aliyuncs.com/compatible-mode/v1"),
    ("togetherai",   "PI_WIRE_OPENAI",    "https://api.together.xyz/v1"),
    ("fireworks-ai", "PI_WIRE_OPENAI",    "https://api.fireworks.ai/inference/v1"),
    ("openrouter",   "PI_WIRE_OPENAI",    "https://openrouter.ai/api/v1"),
]

EXCLUDE_SUBSTRINGS = (
    "embed", "whisper", "tts", "dall-e", "imagine", "image", "video",
    "audio", "moderation", "guard", "transcribe", "realtime", "sora",
    "veo", "lyria", "chirp", "speech", "voice", "rerank", "bge-",
)

ALIAS_RULES = [
    ("anthropic", "sonnet", "sonnet"),
    ("anthropic", "opus", "opus"),
    ("anthropic", "haiku", "haiku"),
    ("openai", "gpt-4o", "gpt4o"),
    ("openai", "gpt-4.1", "gpt41"),
    ("google", "pro", "gemini-pro"),
    ("google", "flash", "gemini-flash"),
    ("xai", "grok", "grok"),
    ("deepseek", "deepseek", "deepseek"),
    ("moonshotai", "kimi", "kimi"),
    ("zhipuai", "glm", "glm"),
]

# Guarantee backward-compatible entries exist even if rotated out of models.dev
FALLBACK_MODELS = [
    ("anthropic", "claude-sonnet-4-5", "sonnet", "PI_WIRE_ANTHROPIC", 200000, 16384, True, 3.0, 15.0, "https://api.anthropic.com"),
    ("openai", "gpt-4o", "gpt4o", "PI_WIRE_OPENAI", 128000, 16384, False, 2.5, 10.0, "https://api.openai.com/v1"),
    ("openai", "gpt-4o-mini", "4o-mini", "PI_WIRE_OPENAI", 128000, 16384, False, 0.15, 0.6, "https://api.openai.com/v1"),
    ("google", "gemini-2.5-flash", "gemini-flash", "PI_WIRE_GOOGLE", 1048576, 65536, True, 0.3, 2.5, "https://generativelanguage.googleapis.com"),
]

LOCAL_MODELS = [
    ("openai-codex", "gpt-5.3-codex", "codex", "PI_WIRE_OPENAI_RESPONSES", 200000, 32768, True, 0.0, 0.0, "https://chatgpt.com/backend-api"),
    ("openai-codex", "gpt-5.2-codex", None, "PI_WIRE_OPENAI_RESPONSES", 200000, 32768, True, 0.0, 0.0, "https://chatgpt.com/backend-api"),
    ("openai-codex", "gpt-5.1-codex", None, "PI_WIRE_OPENAI_RESPONSES", 200000, 32768, True, 0.0, 0.0, "https://chatgpt.com/backend-api"),
    ("openai-codex", "gpt-5-codex", None, "PI_WIRE_OPENAI_RESPONSES", 200000, 32768, True, 0.0, 0.0, "https://chatgpt.com/backend-api"),
    ("openai-codex", "codex-mini-latest", None, "PI_WIRE_OPENAI_RESPONSES", 200000, 32768, True, 0.0, 0.0, "https://chatgpt.com/backend-api"),
    ("github-copilot", "gpt-4.1", "copilot-4.1", "PI_WIRE_OPENAI", 128000, 16384, False, 0.0, 0.0, "https://api.individual.githubcopilot.com"),
    ("github-copilot", "gpt-4o", "copilot-4o", "PI_WIRE_OPENAI", 128000, 16384, False, 0.0, 0.0, "https://api.individual.githubcopilot.com"),
    ("github-copilot", "claude-sonnet-4.5", "copilot-sonnet", "PI_WIRE_OPENAI", 200000, 16384, True, 0.0, 0.0, "https://api.individual.githubcopilot.com"),
    ("github-copilot", "gemini-2.5-pro", "copilot-gemini", "PI_WIRE_OPENAI", 1048576, 65536, True, 0.0, 0.0, "https://api.individual.githubcopilot.com"),
    ("github-copilot", "o4-mini", "copilot-o4-mini", "PI_WIRE_OPENAI", 200000, 32768, True, 0.0, 0.0, "https://api.individual.githubcopilot.com"),
    ("github-copilot", "o3-mini", "copilot-o3-mini", "PI_WIRE_OPENAI", 200000, 32768, True, 0.0, 0.0, "https://api.individual.githubcopilot.com"),
    ("kimi-coding", "kimi-for-coding", "kimi-code", "PI_WIRE_OPENAI", 256000, 16384, True, 0.0, 0.0, "https://api.kimi.com/coding/v1"),
    ("kimi-coding", "kimi-k2.5", None, "PI_WIRE_OPENAI", 256000, 16384, True, 0.0, 0.0, "https://api.kimi.com/coding/v1"),
    ("google-ai-ultra", "gemini-2.5-pro", "ultra-pro", "PI_WIRE_GOOGLE", 1048576, 65536, True, 0.0, 0.0, "https://generativelanguage.googleapis.com"),
    ("google-ai-ultra", "gemini-2.5-flash", "ultra-flash", "PI_WIRE_GOOGLE", 1048576, 65536, True, 0.0, 0.0, "https://generativelanguage.googleapis.com"),
    ("opencode-go", "default", "opencode-go", "PI_WIRE_OPENAI", 128000, 16384, False, 0.0, 0.0, "https://api.opencode.ai/v1"),
    ("ollama", "qwen3-coder:30b", "qwen3-coder", "PI_WIRE_OPENAI", 65536, 8192, True, 0.0, 0.0, "http://127.0.0.1:11434/v1"),
    ("ollama", "qwen2.5-coder:7b", "local", "PI_WIRE_OPENAI", 32768, 8192, False, 0.0, 0.0, "http://127.0.0.1:11434/v1"),
    ("ollama", "llama3.3:70b", "llama", "PI_WIRE_OPENAI", 131072, 8192, False, 0.0, 0.0, "http://127.0.0.1:11434/v1"),
    ("ollama", "deepseek-r1:8b", "r1-local", "PI_WIRE_OPENAI", 32768, 8192, True, 0.0, 0.0, "http://127.0.0.1:11434/v1"),
    ("ollama", "gemma3:27b", "gemma3", "PI_WIRE_OPENAI", 128000, 8192, False, 0.0, 0.0, "http://127.0.0.1:11434/v1"),
    ("lmstudio", "local-model", "lmstudio", "PI_WIRE_OPENAI", 65536, 8192, False, 0.0, 0.0, "http://127.0.0.1:1234/v1"),
    ("openai-compat", "default", "compat", "PI_WIRE_OPENAI", 128000, 8192, False, 0.0, 0.0, "http://127.0.0.1:8080/v1"),
]


def c_str(s):
    if s is None:
        return "NULL"
    esc = s.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n").replace("\r", "")
    return f'"{esc}"'


def is_chat_model(mid, meta):
    low = mid.lower()
    for bad in EXCLUDE_SUBSTRINGS:
        if bad in low:
            return False
    mods = meta.get("modalities") or {}
    out_mods = mods.get("output")
    if isinstance(out_mods, list) and len(out_mods) > 0 and "text" not in out_mods:
        return False
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--input", help="Local JSON file instead of fetching models.dev")
    ap.add_argument("--output", default="src/models_catalog.inc")
    args = ap.parse_args()

    if args.input:
        with open(args.input, "r", encoding="utf-8") as f:
            data = json.load(f)
    else:
        req = urllib.request.Request(
            "https://models.dev/api.json",
            headers={"User-Agent": "pi-c-sync-models/1.0"},
        )
        with urllib.request.urlopen(req, timeout=30) as resp:
            data = json.loads(resp.read().decode("utf-8"))

    rows = []
    seen = set()
    used_aliases = set()
    counts = {}

    for prov, wire, default_url in PROVIDERS:
        pdata = data.get(prov)
        if not isinstance(pdata, dict):
            continue
        models = pdata.get("models") or {}
        if not isinstance(models, dict):
            continue

        candidates = []
        for mid, meta in models.items():
            if not isinstance(meta, dict):
                continue
            if not is_chat_model(mid, meta):
                continue
            rdate = str(meta.get("release_date") or meta.get("last_updated") or "")
            candidates.append((rdate, mid, meta))

        # Sort newest first, then id
        candidates.sort(key=lambda x: (x[0], x[1]), reverse=True)

        pcount = 0
        for _, mid, meta in candidates:
            key = (prov, mid)
            if key in seen:
                continue
            seen.add(key)

            alias = None
            low = mid.lower()
            for ap_prov, needle, aname in ALIAS_RULES:
                if ap_prov == prov and aname not in used_aliases and low == needle:
                    alias = aname
                    used_aliases.add(aname)
                    break
            if alias is None:
                for ap_prov, needle, aname in ALIAS_RULES:
                    if ap_prov == prov and aname not in used_aliases and needle in low:
                        # Avoid assigning exact-family alias to a dated/mini variant if exact ID exists in this provider
                        if needle in models and mid != needle:
                            continue
                        alias = aname
                        used_aliases.add(aname)
                        break

            limit = meta.get("limit") or {}
            ctx = int(limit.get("context") or 128000)
            max_out = int(limit.get("output") or 8192)
            if ctx <= 0:
                ctx = 128000
            if max_out <= 0:
                max_out = 8192
            # Clamp to avoid int overflow on strange upstream values
            ctx = min(ctx, 10_000_000)
            max_out = min(max_out, 1_000_000)

            reasoning = bool(meta.get("reasoning", False))
            model_wire = wire
            if prov == "openai" and (
                reasoning
                or low.startswith(("gpt-5", "gpt-6", "gpt-daybreak", "o1", "o3", "o4"))
                or "codex" in low
            ):
                model_wire = "PI_WIRE_OPENAI_RESPONSES"
            cost = meta.get("cost") or {}
            in_cost = float(cost.get("input") or 0.0)
            out_cost = float(cost.get("output") or 0.0)

            rows.append((prov, mid, alias, model_wire, ctx, max_out, reasoning, in_cost, out_cost, default_url))
            pcount += 1
        counts[prov] = pcount

    # Ensure fallback models exist for compatibility
    for fm in FALLBACK_MODELS:
        prov, mid = fm[0], fm[1]
        if (prov, mid) not in seen:
            alias = fm[2] if fm[2] not in used_aliases else None
            if alias:
                used_aliases.add(alias)
            rows.append((fm[0], fm[1], alias, fm[3], fm[4], fm[5], fm[6], fm[7], fm[8], fm[9]))
            seen.add((prov, mid))
            counts[prov] = counts.get(prov, 0) + 1

    # Add local models
    for lm in LOCAL_MODELS:
        if (lm[0], lm[1]) not in seen:
            alias = lm[2] if lm[2] not in used_aliases else None
            if alias:
                used_aliases.add(alias)
            rows.append((lm[0], lm[1], alias, lm[3], lm[4], lm[5], lm[6], lm[7], lm[8], lm[9]))
            seen.add((lm[0], lm[1]))
            counts[lm[0]] = counts.get(lm[0], 0) + 1

    with open(args.output, "w", encoding="utf-8") as f:
        f.write("/* Auto-generated by scripts/sync_models.py from https://models.dev/api.json */\n")
        f.write(f"/* Total models: {len(rows)} across {len(counts)} providers */\n")
        for r in rows:
            prov, mid, alias, wire, ctx, max_out, reasoning, in_c, out_c, url = r
            f.write(
                f"    {{ {c_str(prov)}, {c_str(mid)}, {c_str(alias)}, {wire}, "
                f"{ctx}, {max_out}, {'true' if reasoning else 'false'}, "
                f"{in_c:.4g}, {out_c:.4g}, {c_str(url)} }},\n"
            )

    print(f"Wrote {len(rows)} models across {len(counts)} providers to {args.output}")
    for k, v in counts.items():
        print(f"  {k:<15} {v}")


if __name__ == "__main__":
    main()
