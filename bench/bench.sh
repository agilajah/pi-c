#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
FTLC="${HOME}/.ftlc/bin/ftlc"
CORE_SRCS=(src/str.c src/json.c src/http.c src/settings.c src/oauth.c src/screen.c src/provider.c src/tools.c src/ext.c src/session.c src/context.c src/codemode.c src/mcp.c src/goal.c src/subagent.c src/agent.c src/rebuild.c src/tui.c src/modes.c src/main.c)
EXT_SRCS=(ext/*.c)
QJS_SRC="vendor/quickjs/quickjs-amalgam.c"

TMP="$(mktemp -d /tmp/pi_bench_XXXXXX)"
SERVER_PID=""
cleanup() {
    if [ -n "$SERVER_PID" ]; then kill "$SERVER_PID" 2>/dev/null || true; fi
    rm -rf "$TMP"
}
trap cleanup EXIT

cd "$ROOT"
./scripts/gen_ext_registry.sh src/ext_registry.inc "${EXT_SRCS[@]}"

echo "=== Build time (including QuickJS-ng) ==="
python3 - "$FTLC" "$ROOT" "$TMP" "$QJS_SRC" "${CORE_SRCS[@]}" -- "${EXT_SRCS[@]}" <<'PY'
import subprocess, time, sys, os

ftlc = sys.argv[1]
root = sys.argv[2]
tmp = sys.argv[3]
qjs = sys.argv[4]
rest = sys.argv[5:]
sep = rest.index("--")
srcs = rest[:sep] + rest[sep+1:]

def bench(name, cmd, out):
    t0 = time.perf_counter()
    subprocess.run(cmd, check=True)
    ms = (time.perf_counter() - t0) * 1000
    sz = os.path.getsize(out) / 1024
    print(f"  {name:<16} {ms:7.1f} ms   binary: {sz:6.1f} KB")

bench("ftlc", [ftlc, "-Iinclude", "-Isrc", "-Ivendor/quickjs", f'-DPI_SRC_DIR="{root}"', "-o", f"{tmp}/pi_ftlc"] + srcs + [qjs], f"{tmp}/pi_ftlc")
bench("clang -O3", ["cc", "-std=c11", "-O3", "-w", "-D_POSIX_C_SOURCE=200809L", "-D_DEFAULT_SOURCE", "-D_DARWIN_C_SOURCE", "-Iinclude", "-Isrc", "-Ivendor/quickjs", f'-DPI_SRC_DIR="{root}"', "-o", f"{tmp}/pi_clang"] + srcs + [qjs, "-lm", "-lpthread"], f"{tmp}/pi_clang")
PY

echo ""
echo "=== Startup & Peak RSS (FTLC binary) ==="
python3 - "$TMP/pi_ftlc" <<'PY'
import subprocess, time, sys, re

bin_path = sys.argv[1]
for args in [["--version"], ["--list-models"]]:
    times = []
    rss_kb = 0
    for _ in range(10):
        t0 = time.perf_counter()
        p = subprocess.run(["/usr/bin/time", "-l", bin_path] + args, capture_output=True, text=True, check=True)
        times.append((time.perf_counter() - t0) * 1000)
        m = re.search(r"(\d+)\s+maximum resident set size", p.stderr)
        if m:
            rss_kb = int(m.group(1)) / 1024
    avg = sum(times) / len(times)
    # Note: macOS /usr/bin/time -l reports bytes for max RSS
    print(f"  {' '.join(args):<16} avg {avg:6.2f} ms (min {min(times):5.2f} ms)  RSS: {rss_kb/1024:5.2f} MB")
PY

echo ""
echo "=== Mock-LLM streaming reply latency ==="
PORT_FILE="$TMP/port"
python3 - "$PORT_FILE" <<'PY' &
import http.server, json, sys
port_file = sys.argv[1]
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        self.rfile.read(n)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        for tok in ["Hello ", "from ", "pi-c ", "compiled ", "with ", "FTLC!"]:
            self.wfile.write(("data: " + json.dumps({"choices": [{"delta": {"content": tok}}]}) + "\n\n").encode())
            self.wfile.flush()
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()
srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
open(port_file, "w").write(str(srv.server_address[1]))
srv.serve_forever()
PY
SERVER_PID=$!
for _ in $(seq 1 50); do [ -s "$PORT_FILE" ] && break; sleep 0.05; done
PORT="$(cat "$PORT_FILE")"

python3 - "$TMP/pi_ftlc" "$PORT" <<'PY'
import subprocess, time, sys, re, os
bin_path, port = sys.argv[1], sys.argv[2]
env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")
times = []
rss_mb = 0
for _ in range(5):
    t0 = time.perf_counter()
    p = subprocess.run(["/usr/bin/time", "-l", bin_path, "--no-session", "--provider", "openai-compat", "--model", "mock", "--api-key", "x", "--print", "hi"],
                       capture_output=True, text=True, env=env, check=True)
    times.append((time.perf_counter() - t0) * 1000)
    m = re.search(r"(\d+)\s+maximum resident set size", p.stderr)
    if m:
        rss_mb = int(m.group(1)) / (1024 * 1024)
print(f"  e2e mock reply   avg {sum(times)/len(times):6.2f} ms (min {min(times):5.2f} ms)  RSS: {rss_mb:5.2f} MB")
PY

echo ""
echo "=== Self-rebuild with a new extension ==="
mkdir -p "$TMP/proj/.pi/c-extensions"
cat > "$TMP/proj/.pi/c-extensions/bench_ext.c" <<'C'
#include "pi_ext.h"
#include <stdio.h>
static int bcmd(const char *a, void *u) { (void)a; (void)u; puts("ok"); return 0; }
PI_EXTENSION(bench_ext) {
    PiExtCommand cmd = { "bcmd", "bench cmd", bcmd, NULL };
    api->register_command(api, &cmd);
}
C
(cd "$TMP/proj" && PI_SRC_DIR="$ROOT" "$TMP/pi_ftlc" rebuild --out "$TMP/pi_rebuilt")
# Restore clean registry
"$ROOT/scripts/gen_ext_registry.sh" "$ROOT/src/ext_registry.inc" "${EXT_SRCS[@]}"
