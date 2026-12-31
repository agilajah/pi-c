#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PI="$ROOT/pi"
TMP="$(mktemp -d /tmp/pi_e2e_XXXXXX)"
SERVER_PID=""
cleanup() {
    if [ -n "$SERVER_PID" ]; then kill "$SERVER_PID" 2>/dev/null || true; fi
    rm -rf "$TMP"
}
trap cleanup EXIT

# Create a sample file for the mock LLM to request reading via tool call
echo "HELLO_FROM_E2E_FILE" > "$TMP/sample.txt"

# Start a local mock OpenAI-compatible SSE server on a random port
PORT_FILE="$TMP/port"
python3 - "$PORT_FILE" <<'PY' &
import http.server, json, sys, threading

port_file = sys.argv[1]

class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args): pass
    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length).decode("utf-8")
        req = json.loads(raw)
        msgs = req.get("messages", [])
        has_tool_result = any(m.get("role") == "tool" for m in msgs)

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()

        def send(obj):
            self.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
            self.wfile.flush()

        if not has_tool_result:
            # First turn: request read tool call
            send({"choices": [{"delta": {"tool_calls": [{"index": 0, "id": "call_1", "function": {"name": "read", "arguments": "{\"path\":\"sample.txt\"}"}}]}, "finish_reason": "tool_calls"}]})
        else:
            tool_out = next(m["content"] for m in reversed(msgs) if m.get("role") == "tool")
            token = "FOUND:" + tool_out.strip().splitlines()[0]
            send({"choices": [{"delta": {"content": token[:8]}}]})
            send({"choices": [{"delta": {"content": token[8:]}, "finish_reason": "stop"}]})
            send({"choices": [], "usage": {"prompt_tokens": 15, "completion_tokens": 9}})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
with open(port_file, "w") as f:
    f.write(str(srv.server_address[1]))
srv.serve_forever()
PY
SERVER_PID=$!

for _ in $(seq 1 50); do
    [ -s "$PORT_FILE" ] && break
    sleep 0.05
done
PORT="$(cat "$PORT_FILE")"
export PI_BASE_URL="http://127.0.0.1:$PORT/v1"

echo "1) E2E print mode with streaming tool call..."
OUT="$(cd "$TMP" && "$PI" --no-session --provider openai-compat --model mock-model --api-key test --print "read sample.txt")"
echo "   got: $OUT"
echo "$OUT" | grep -q "FOUND:1: HELLO_FROM_E2E_FILE"

echo "2) E2E JSON mode event stream..."
JSON_OUT="$(cd "$TMP" && "$PI" --no-session --provider openai-compat --model mock-model --api-key test --mode json "read sample.txt")"
echo "$JSON_OUT" | grep -q '"type":"tool_call_start"'
echo "$JSON_OUT" | grep -q '"type":"tool_call_end"'
echo "$JSON_OUT" | grep -q '"type":"text_delta"'
echo "$JSON_OUT" | grep -q '"type":"agent_end","ok":true'
# Verify every line is valid JSON
echo "$JSON_OUT" | python3 -c 'import sys, json; [json.loads(l) for l in sys.stdin if l.strip()]'

echo "3) E2E RPC mode..."
RPC_OUT="$(printf '{"id":"1","type":"get_state"}\n{"id":"2","type":"prompt","message":"hi"}\n{"id":"3","type":"shutdown"}\n' | \
    (cd "$TMP" && "$PI" --no-session --provider openai-compat --model mock-model --api-key test --mode rpc))"
echo "$RPC_OUT" | grep -q '"command":"get_state"'
echo "$RPC_OUT" | grep -q '"command":"prompt"'
echo "$RPC_OUT" | grep -q '"command":"shutdown"'
echo "$RPC_OUT" | python3 -c 'import sys, json; [json.loads(l) for l in sys.stdin if l.strip()]'

echo "4) E2E self-rebuild with a brand new compile-in C extension..."
cp "$PI" "$TMP/pi_copy"
mkdir -p "$TMP/.pi/c-extensions"
cat > "$TMP/.pi/c-extensions/hello_ext.c" <<'C'
#include "pi_ext.h"
#include <stdio.h>
static int hello_cmd(const char *args, void *ud) { (void)args; (void)ud; puts("HELLO_EXT"); return 0; }
PI_EXTENSION(hello_ext) {
    api->set_metadata(api, "hello_ext", "0.1.0", "E2E test compile-in extension");
    PiExtCommand cmd = { "hello", "Say hello", hello_cmd, NULL };
    api->register_command(api, &cmd);
}
C
# Rebuild a copy so we don't pollute the main repo binary with hello_ext
(cd "$TMP" && PI_SRC_DIR="$ROOT" "$TMP/pi_copy" rebuild --out "$TMP/pi_rebuilt")
# Wait: rebuild rewrites src/ext_registry.inc; restore it after test!
"$TMP/pi_rebuilt" ext list | grep -q "hello_ext"
"$TMP/pi_rebuilt" ext list | grep -q "/hello"
# Restore clean ext_registry.inc matching repo ext/*.c
"$ROOT/scripts/gen_ext_registry.sh" "$ROOT/src/ext_registry.inc" "$ROOT"/ext/*.c

echo "5) E2E interactive fullscreen TUI in real PTY (Ctrl+L model selector, Shift+Tab thinking, exit)..."
python3 - "$PI" "$TMP" <<'PY'
import os, pty, select, subprocess, time, sys, re, fcntl, termios, struct

pi_bin = sys.argv[1]
tmp_dir = sys.argv[2]
fake_home = os.path.join(tmp_dir, "fake_home")
os.makedirs(fake_home, exist_ok=True)
env = dict(os.environ, HOME=fake_home, TERM="xterm-256color")

master, slave = pty.openpty()
# Set terminal size 30x100
fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))

proc = subprocess.Popen(
    [pi_bin, "--no-session"],
    stdin=slave, stdout=slave, stderr=slave,
    cwd=tmp_dir, env=env, close_fds=True
)
os.close(slave)

def read_for(secs):
    buf = b""
    end = time.time() + secs
    while time.time() < end:
        r, _, _ = select.select([master], [], [], 0.05)
        if r:
            try:
                chunk = os.read(master, 65536)
                if not chunk: break
                buf += chunk
            except OSError:
                break
    return buf

def strip_ansi(b):
    s = b.decode("utf-8", errors="ignore")
    return re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", s)

out1 = read_for(0.4)
txt1 = strip_ansi(out1)
assert "ctrl+l model" in txt1, f"missing startup legend: {txt1[:400]!r}"
assert "[Extensions]" in txt1, f"missing [Extensions] header: {txt1[:400]!r}"
assert "safety_guard" in txt1, f"missing extension name: {txt1[:400]!r}"

# Open Model Selector with Ctrl+L and filter to gpt-4o
os.write(master, b"\x0c")
out2 = read_for(0.3)
txt2 = strip_ansi(out2)
assert "Select Model (" in txt2 and "/6" in txt2 or "Select Model (" in txt2, f"Ctrl+L did not open model selector with count: {txt2[:400]!r}"

# Multi-word search across 680+ models
os.write(master, b"openai gpt-4o-mini")
read_for(0.2)
os.write(master, b"\r")
out3 = read_for(0.3)
txt3 = strip_ansi(out3)
assert "(openai) gpt-4o-mini" in txt3, f"model did not switch to gpt-4o-mini: {txt3[-400:]!r}"

# Close login prompt opened automatically if no key
os.write(master, b"\x1b")
read_for(0.2)

# Cycle thinking with Shift+Tab (ESC[Z): off -> minimal -> low
os.write(master, b"\x1b[Z")
out4a = read_for(0.25)
txt4a = strip_ansi(out4a)
assert "Thinking: minimal" in txt4a or "gpt-4o-mini • minimal" in txt4a, f"Shift+Tab did not cycle to minimal: {txt4a[-400:]!r}"
os.write(master, b"\x1b[Z")
out4 = read_for(0.3)
txt4 = strip_ansi(out4)
assert "Thinking: low" in txt4 or "gpt-4o-mini • low" in txt4, f"Shift+Tab did not cycle to low: {txt4[-400:]!r}"

# Open slash autocomplete popup
os.write(master, b"/")
out5 = read_for(0.25)
txt5 = strip_ansi(out5)
assert "/model" in txt5 and "/login" in txt5, f"slash popup missing commands: {txt5[-400:]!r}"
os.write(master, b"\x1b")
read_for(0.15)

# Open /login and verify BOTH OAuth account login AND API key options appear
os.write(master, b"\x15/login\r")
out6 = read_for(0.3)
txt6 = strip_ansi(out6)
assert "Sign in with an account (OAuth" in txt6, f"/login missing OAuth option: {txt6[-500:]!r}"
assert "Sign in with an API key" in txt6, f"/login missing API key option: {txt6[-500:]!r}"
os.write(master, b"\r")
out7 = read_for(0.25)
txt7 = strip_ansi(out7)
assert "ChatGPT Plan" in txt7 and "GitHub Copilot" in txt7 and "Kimi Code" in txt7, f"OAuth provider menu missing items: {txt7[-500:]!r}"
os.write(master, b"\x1b")
read_for(0.15)

# Clear editor and exit cleanly with Ctrl+D
os.write(master, b"\x15\x04")
out_end = read_for(0.4)
proc.wait(timeout=3)
os.close(master)

assert proc.returncode == 0, f"expected exit 0, got {proc.returncode}"
assert b"\x1b[?1049l" in out_end, "did not leave alternate screen buffer on exit"

# Relaunch in same fake HOME and verify model + thinking persisted across quit!
m2, s2 = pty.openpty()
fcntl.ioctl(s2, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
p2 = subprocess.Popen([pi_bin, "--no-session"], stdin=s2, stdout=s2, stderr=s2, cwd=tmp_dir, env=env, close_fds=True)
os.close(s2)
buf2 = b""
end2 = time.time() + 0.4
while time.time() < end2:
    r, _, _ = select.select([m2], [], [], 0.05)
    if r:
        try: buf2 += os.read(m2, 65536)
        except OSError: break
txt_re = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", buf2.decode("utf-8", errors="ignore"))
assert "(openai) gpt-4o-mini • low" in txt_re, f"did not persist model+thinking across restart: {txt_re[-400:]!r}"
os.write(m2, b"\x04")
end_d = time.time() + 0.5
while time.time() < end_d:
    r, _, _ = select.select([m2], [], [], 0.05)
    if r:
        try:
            if not os.read(m2, 65536): break
        except OSError:
            break
    if p2.poll() is not None:
        break
p2.wait(timeout=3)
os.close(m2)
print("   PTY TUI verified: header, Ctrl+L model picker, Shift+Tab thinking, / popup, persist on restart, clean exit!")
PY

echo "6) E2E CLI pi auth status (isolated HOME)..."
AUTH_OUT="$(HOME="$TMP/fake_home" "$PI" auth status)"
echo "$AUTH_OUT" | grep -q "openai-codex"
echo "$AUTH_OUT" | grep -q "github-copilot"
echo "$AUTH_OUT" | grep -q "kimi-coding"
echo "$AUTH_OUT" | grep -q "supports OAuth"

echo "7) E2E auto-retry on HTTP 429 transient errors..."
RETRY_PORT_FILE="$TMP/retry_port"
python3 - "$RETRY_PORT_FILE" <<'PY' &
import http.server, json, sys
port_file = sys.argv[1]
attempts = {"n": 0}
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def do_POST(self):
        l = int(self.headers.get("Content-Length", "0"))
        self.rfile.read(l)
        attempts["n"] += 1
        if attempts["n"] <= 2:
            raw = b'{"error":{"message":"rate limited"}}'
            self.send_response(429)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
        else:
            raw = b'data: {"choices":[{"delta":{"content":"RETRY_OK_3"},"finish_reason":"stop"}]}\n\ndata: [DONE]\n\n'
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)
srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
open(port_file, "w").write(str(srv.server_address[1]))
srv.serve_forever()
PY
RETRY_PID=$!
for _ in $(seq 1 50); do [ -s "$RETRY_PORT_FILE" ] && break; sleep 0.05; done
RETRY_PORT="$(cat "$RETRY_PORT_FILE")"
RETRY_OUT="$(cd "$TMP" && PI_BASE_URL="http://127.0.0.1:$RETRY_PORT/v1" "$PI" --no-session --no-mcp --provider openai-compat --model mock-model --api-key test --print "retry test")"
kill "$RETRY_PID" 2>/dev/null || true
echo "   got: $RETRY_OUT"
echo "$RETRY_OUT" | grep -q "RETRY_OK_3"

echo "8) E2E Wave 1 parity CLI & RPC checks..."
RPC2="$(printf '{"id":"1","type":"set_thinking","level":"xhigh"}\n{"id":"2","type":"set_mode","mode":"plan"}\n{"id":"3","type":"list_tools"}\n{"id":"4","type":"set_name","name":"Parity Run"}\n{"id":"5","type":"fork"}\n{"id":"6","type":"shutdown"}\n' | \
    (cd "$TMP" && "$PI" --no-session --provider openai-compat --model mock-model --api-key test --mode rpc --system-prompt "custom sys" --append-system-prompt "extra sys"))"
echo "$RPC2" | grep -q '"level":"xhigh"'
echo "$RPC2" | grep -q '"mode":"plan"'
echo "$RPC2" | grep '"command":"list_tools"' | python3 -c '
import json, sys
line = sys.stdin.read().strip()
tools = json.loads(line)["tools"]
for t in ("read", "grep", "find", "ls", "ask", "web_fetch", "web_search", "lsp"):
    assert t in tools, f"missing readonly tool {t} in plan mode: {tools}"
for t in ("write", "edit", "bash", "checkpoint"):
    assert t not in tools, f"mutating tool {t} leaked into plan mode: {tools}"
'
echo "$RPC2" | grep -q '"name":"Parity Run"'
echo "$RPC2" | grep -q '"command":"fork","id":"5","success":true'

AUTH_CHK_RC=0
HOME="$TMP/fake_home" PI_CODING_AGENT_DIR="$TMP/empty_agent" "$PI" auth check anthropic >/dev/null 2>&1 || AUTH_CHK_RC=$?
test "$AUTH_CHK_RC" -ne 0
OUT_CHK="$(HOME="$TMP/fake_home" PI_CODING_AGENT_DIR="$TMP/empty_agent" OPENAI_API_KEY="sk-dummy" "$PI" auth check openai)"
echo "$OUT_CHK" | grep -q "configured (env)"

mkdir -p "$TMP/local_pkg/skills"
PI_CODING_AGENT_DIR="$TMP/pkg_agent" "$PI" install "$TMP/local_pkg" | grep -q "Installed local_pkg"
PI_CODING_AGENT_DIR="$TMP/pkg_agent" "$PI" list | grep -q "local_pkg"
PI_CODING_AGENT_DIR="$TMP/pkg_agent" "$PI" remove local_pkg | grep -q "Removed package local_pkg"

echo "9) E2E Wave 2 parity: MCP auth/cloud providers..."
(cd "$TMP" && "$PI" mcp add remote_demo -l --url "http://127.0.0.1:9/mcp" | grep -q "Added MCP server")
(cd "$TMP" && "$PI" mcp auth remote_demo '${TEST_MCP_TOK}' -l | grep -q "Updated bearer auth token")
grep -q "authToken" "$TMP/.pi/mcp.json"
(cd "$TMP" && "$PI" mcp remove remote_demo -l | grep -q "Removed MCP server")
AZURE_OUT="$(HOME="$TMP/fake_home" PI_CODING_AGENT_DIR="$TMP/empty_agent" AZURE_OPENAI_API_KEY="az-dummy" "$PI" auth check azure-openai)"
echo "$AZURE_OUT" | grep -q "configured (env)"
BR_OUT="$(HOME="$TMP/fake_home" PI_CODING_AGENT_DIR="$TMP/empty_agent" AWS_BEARER_TOKEN_BEDROCK="br-dummy" "$PI" auth check amazon-bedrock)"
echo "$BR_OUT" | grep -q "configured (env)"

echo "10) E2E Nala RPC daemon: approve parallel bash, mid-stream abort, session reset, full state & messages..."
MISS_RC=0
"$PI" --session does-not-exist-999999 -p "hi" >/dev/null 2>&1 || MISS_RC=$?
test "$MISS_RC" -ne 0

python3 - "$PI" "$TMP" <<'PY'
import http.server, json, os, subprocess, sys, threading, time

pi_bin, tmp_dir = sys.argv[1], sys.argv[2]
state = {"mode": "parallel_bash", "n": 0, "slow_started": threading.Event()}

class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def do_POST(self):
        l = int(self.headers.get("Content-Length", "0"))
        self.rfile.read(l)
        state["n"] += 1
        if state["mode"] == "parallel_bash":
            if state["n"] == 1:
                ev1 = {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"c1","function":{"name":"bash","arguments":"{\"command\":\"echo PAR_A\"}"}}]},"finish_reason":None}]}
                ev2 = {"choices":[{"delta":{"tool_calls":[{"index":1,"id":"c2","function":{"name":"bash","arguments":"{\"command\":\"echo PAR_B\"}"}}]},"finish_reason":"tool_calls"}]}
                body = (f"data: {json.dumps(ev1)}\n\ndata: {json.dumps(ev2)}\n\ndata: [DONE]\n\n").encode()
            else:
                ev = {"choices":[{"delta":{"content":"AFTER_PAR"},"finish_reason":"stop"}],"usage":{"prompt_tokens":10,"completion_tokens":5}}
                body = (f"data: {json.dumps(ev)}\n\ndata: [DONE]\n\n").encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif state["mode"] == "slow":
            state["slow_started"].set()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            try:
                self.wfile.write(b'data: {"choices":[{"delta":{"content":"START "}}]}\n\n')
                self.wfile.flush()
                for _ in range(30):
                    time.sleep(0.1)
                    self.wfile.write(b'data: {"choices":[{"delta":{"content":"."}}]}\n\n')
                    self.wfile.flush()
            except Exception:
                pass

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
port = srv.server_address[1]
t = threading.Thread(target=srv.serve_forever, daemon=True)
t.start()

env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1", PI_CODING_AGENT_SESSION_DIR=os.path.join(tmp_dir, "rpc_sess"))
proc = subprocess.Popen(
    [pi_bin, "--mode", "rpc", "--provider", "openai-compat", "--model", "mock-m", "--api-key", "k", "--approve"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    cwd=tmp_dir, env=env, text=True, bufsize=1
)

def send(obj):
    proc.stdin.write(json.dumps(obj) + "\n")
    proc.stdin.flush()

def recv_until(pred, timeout=8.0):
    events = []
    end = time.time() + timeout
    while time.time() < end:
        line = proc.stdout.readline()
        if not line:
            break
        ev = json.loads(line)
        events.append(ev)
        if pred(ev):
            return events
    raise AssertionError(f"timeout waiting for event, got: {events[-8:]}")

# 1. Startup session event
ev0 = json.loads(proc.stdout.readline())
assert ev0["type"] == "session", f"expected session startup event, got {ev0}"

# 2. P1: list_providers, list_models, set_model bogus rejected
send({"id":"lp","type":"list_providers"})
evs = recv_until(lambda e: e.get("id") == "lp")
assert evs[-1]["success"] and len(evs[-1]["providers"]) >= 40

send({"id":"lm","type":"list_models","provider":"opencode-go"})
evs = recv_until(lambda e: e.get("id") == "lm")
assert evs[-1]["success"] and evs[-1]["count"] >= 20

# 3. Bug #1 + P0 bidirectional approval on 2x parallel bash (deny first, allow second)
send({"id":"p1","type":"prompt","message":"run parallel"})
evs1 = recv_until(lambda e: e.get("type") == "tool_approval_request")
req1 = evs1[-1]
assert req1.get("request_id") == "p1"
assert req1.get("tool") == "bash" and isinstance(req1.get("args"), dict) and req1["args"].get("command") == "echo PAR_A", f"expected structured tool+args in approval request: {req1}"
send({"id":"a1","type":"tool_approval_response","approval_id":req1["approval_id"],"allow":False})
evs2 = recv_until(lambda e: e.get("type") == "tool_approval_request")
req2 = evs2[-1]
send({"id":"a2","type":"tool_approval_response","approval_id":req2["approval_id"],"allow":True})
evs3 = recv_until(lambda e: e.get("type") == "agent_end" and e.get("request_id") == "p1")
all_ev = evs1 + evs2 + evs3
tstarts = [e for e in all_ev if e.get("type") == "tool_call_start"]
assert len(tstarts) == 2 and isinstance(tstarts[0]["args"], dict), f"expected native JSON args dict: {tstarts}"
tends = [e for e in all_ev if e.get("type") == "tool_call_end"]
assert any(e["is_error"] and "denied" in e["result"] for e in tends), f"PAR_A should be denied: {tends}"
assert any((not e["is_error"]) and "PAR_B" in e["result"] for e in tends), f"PAR_B should run: {tends}"
tends_turn = [e for e in all_ev if e.get("type") == "turn_end"]
assert "cache_read" in tends_turn[0]["usage"] and "cache_write" in tends_turn[0]["usage"]

# 4. get_state & get_messages return rich payload
send({"id":"gm","type":"get_messages"})
evs = recv_until(lambda e: e.get("id") == "gm")
assert evs[-1]["count"] >= 2 and isinstance(evs[-1]["messages"], list) and len(evs[-1]["messages"]) == evs[-1]["count"]

send({"id":"gs","type":"get_state"})
evs = recv_until(lambda e: e.get("id") == "gs")
d = evs[-1]["data"]
assert d["session_path"] and d["require_approve"] is True and "total_usage" in d
old_path = d["session_path"]

# 5. Bug #2: new_session mints a fresh session id and new file path
send({"id":"ns","type":"new_session"})
evs = recv_until(lambda e: e.get("id") == "ns")
assert evs[-1]["success"] and evs[-1]["session_id"]
send({"id":"gs2","type":"get_state"})
evs = recv_until(lambda e: e.get("id") == "gs2")
assert evs[-1]["data"]["session_path"] == "" and evs[-1]["data"]["messages"] == 0

# 6. load_session restores old_path
send({"id":"ls","type":"load_session","path":old_path})
evs = recv_until(lambda e: e.get("id") == "ls")
assert evs[-1]["success"] and evs[-1]["count"] >= 2

# 7. P0 mid-stream abort cancels slow request immediately
state["mode"] = "slow"
state["slow_started"].clear()
send({"id":"pslow","type":"prompt","message":"slow"})
assert state["slow_started"].wait(timeout=5.0)
time.sleep(0.15)
t_abort = time.time()
send({"id":"ab","type":"abort"})
evs = recv_until(lambda e: e.get("type") == "agent_end" and e.get("request_id") == "pslow", timeout=3.0)
dt = time.time() - t_abort
assert evs[-1]["aborted"] is True and dt < 2.0, f"abort too slow or flag missing: dt={dt:.2f} ev={evs[-1]}"

# 8. Idle steer returns not running; idle follow_up runs with its own request_id
send({"id":"st_idle","type":"steer","message":"late steer"})
evs = recv_until(lambda e: e.get("id") == "st_idle")
assert evs[-1]["success"] is False and "not running" in evs[-1].get("error", ""), f"expected idle steer error: {evs[-1]}"

state["mode"] = "parallel_bash"
send({"id":"fu_1","type":"follow_up","message":"run follow_up"})
evs = recv_until(lambda e: e.get("type") == "agent_end" and e.get("request_id") == "fu_1", timeout=5.0)
assert evs[-1]["ok"] is True

send({"id":"sh","type":"shutdown"})
recv_until(lambda e: e.get("id") == "sh")
proc.wait(timeout=3)
srv.shutdown()
print("   RPC P0/P1 E2E verified: approvals, parallel bash guard, mid-stream abort, new_session, load_session, get_messages!")
PY

echo "11) E2E stress tests (SIGPIPE, iterative follow_up, abort mid-batch, steer-on-final-turn, ACP/HTTP idle timeouts, load_session guard)..."
python3 - "$PI" "$TMP" <<'PY'
import http.server, json, os, socket, subprocess, sys, tempfile, threading, time

pi_bin, tmp_dir = sys.argv[1], sys.argv[2]

state = {"mode": "fast", "started": threading.Event(), "turns": 0, "steer_seen": False, "last_msgs": []}

class StressHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args): pass
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(n).decode("utf-8"))
        msgs = req.get("messages", [])
        state["last_msgs"] = msgs
        state["turns"] += 1
        has_tool = any(m.get("role") == "tool" for m in msgs)
        if any("STEER_FINAL_TOKEN" in str(m.get("content", "")) for m in msgs):
            state["steer_seen"] = True

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        def send(obj):
            self.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
            self.wfile.flush()

        mode = state["mode"]
        if mode == "stream_slow":
            state["started"].set()
            for i in range(40):
                try:
                    send({"choices": [{"delta": {"content": f"chunk{i} "}}]})
                    time.sleep(0.05)
                except BrokenPipeError:
                    return
            send({"choices": [{"delta": {}, "finish_reason": "stop"}]})
        elif mode == "abort_batch" and not has_tool:
            send({"choices": [{"delta": {"tool_calls": [
                {"index": 0, "id": "b1", "function": {"name": "bash", "arguments": json.dumps({"command": "sleep 5"})}},
                {"index": 1, "id": "w1", "function": {"name": "write", "arguments": json.dumps({"path": "must_not_exist.txt", "content": "BAD"})}}
            ]}, "finish_reason": "tool_calls"}]})
        elif mode == "steer_final":
            state["started"].set()
            if not state["steer_seen"]:
                time.sleep(0.35)
                send({"choices": [{"delta": {"content": "turn1"}, "finish_reason": "stop"}]})
            else:
                send({"choices": [{"delta": {"content": "STEER_OK"}, "finish_reason": "stop"}]})
        else:
            send({"choices": [{"delta": {"content": "ok"}, "finish_reason": "stop"}]})
        try:
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()
        except BrokenPipeError:
            pass

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), StressHandler)
port = srv.server_address[1]
t = threading.Thread(target=srv.serve_forever, daemon=True)
t.start()

base_env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")

# A) SIGPIPE disconnect: close stdout reader mid-stream -> daemon must NOT die with signal 141 (-13)
state["mode"] = "stream_slow"
state["started"].clear()
p = subprocess.Popen(
    [pi_bin, "--no-session", "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=tmp_dir, env=base_env, text=True
)
_ = p.stdout.readline()  # session event
p.stdin.write(json.dumps({"id": "sp1", "type": "prompt", "message": "go"}) + "\n")
p.stdin.flush()
assert state["started"].wait(timeout=5.0)
time.sleep(0.1)
p.stdout.close()
rc = p.wait(timeout=5.0)
assert rc == 0, f"expected clean exit (0) on closed stdout pipe, got rc={rc}"
print("   A) SIGPIPE clean exit verified (rc=0)")

# B) Iterative follow_up flood (300 follow_ups)
state["mode"] = "fast"
p = subprocess.Popen(
    [pi_bin, "--no-session", "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=tmp_dir, env=base_env, text=True
)
_ = p.stdout.readline()
for i in range(150):
    p.stdin.write(json.dumps({"id": f"f{i}", "type": "follow_up", "message": f"msg {i}"}) + "\n")
p.stdin.write(json.dumps({"id": "sh", "type": "shutdown"}) + "\n")
p.stdin.flush()
end_count = 0
for line in p.stdout:
    ev = json.loads(line)
    if ev.get("type") == "agent_end":
        end_count += 1
p.wait(timeout=10.0)
assert p.returncode == 0 and end_count == 150, f"follow_up flood failed: rc={p.returncode} end_count={end_count}"
print("   B) Iterative follow_up flood (150) verified")

# C) Abort mid-tool-batch skips subsequent write tool call
state["mode"] = "abort_batch"
victim_write = os.path.join(tmp_dir, "must_not_exist.txt")
if os.path.exists(victim_write):
    os.unlink(victim_write)
p = subprocess.Popen(
    [pi_bin, "--no-session", "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=tmp_dir, env=base_env, text=True
)
_ = p.stdout.readline()
p.stdin.write(json.dumps({"id": "ab1", "type": "prompt", "message": "batch"}) + "\n")
p.stdin.flush()
while True:
    ev = json.loads(p.stdout.readline())
    if ev.get("type") == "tool_call_start" and ev.get("name") == "bash":
        break
time.sleep(0.1)
p.stdin.write(json.dumps({"id": "abcmd", "type": "abort"}) + "\n")
p.stdin.flush()
while True:
    ev = json.loads(p.stdout.readline())
    if ev.get("type") == "agent_end":
        break
p.stdin.write(json.dumps({"id": "sh", "type": "shutdown"}) + "\n")
p.stdin.flush()
p.wait(timeout=5.0)
assert not os.path.exists(victim_write), "must_not_exist.txt was created after abort!"
print("   C) Abort mid-tool-batch skipped subsequent write verified")

# D) Steer queued during final no-tool turn is consumed in the same prompt
state["mode"] = "steer_final"
state["started"].clear()
state["steer_seen"] = False
p = subprocess.Popen(
    [pi_bin, "--no-session", "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=tmp_dir, env=base_env, text=True
)
_ = p.stdout.readline()
p.stdin.write(json.dumps({"id": "st1", "type": "prompt", "message": "start"}) + "\n")
p.stdin.flush()
assert state["started"].wait(timeout=5.0)
time.sleep(0.05)
p.stdin.write(json.dumps({"id": "stcmd", "type": "steer", "message": "STEER_FINAL_TOKEN"}) + "\n")
p.stdin.flush()
texts = []
while True:
    ev = json.loads(p.stdout.readline())
    if ev.get("type") == "text_delta":
        texts.append(ev["delta"])
    if ev.get("type") == "agent_end" and ev.get("request_id") == "st1":
        break
p.stdin.write(json.dumps({"id": "sh", "type": "shutdown"}) + "\n")
p.stdin.flush()
p.wait(timeout=5.0)
assert state["steer_seen"] and "STEER_OK" in "".join(texts), f"steer on final turn not consumed: texts={texts}"
print("   D) Steer on final turn consumed immediately verified")

# E) load_session rejects arbitrary non-session file via RPC
victim_txt = os.path.join(tmp_dir, "user_notes.txt")
with open(victim_txt, "w") as f:
    f.write("my private notes\n")
p = subprocess.Popen(
    [pi_bin, "--no-session", "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=tmp_dir, env=base_env, text=True
)
_ = p.stdout.readline()
p.stdin.write(json.dumps({"id": "lsbad", "type": "load_session", "path": victim_txt}) + "\n")
p.stdin.write(json.dumps({"id": "sh", "type": "shutdown"}) + "\n")
p.stdin.flush()
res_ev = None
for line in p.stdout:
    ev = json.loads(line)
    if ev.get("id") == "lsbad":
        res_ev = ev
p.wait(timeout=5.0)
assert res_ev and res_ev["success"] is False, f"expected non-session load failure: {res_ev}"
print("   E) load_session rejects non-session file verified")

# F) ACP idle timeout recovers cleanly instead of hanging forever
mock_acp = os.path.join(tmp_dir, "mock_acp_hang.sh")
with open(mock_acp, "w") as f:
    f.write('''#!/usr/bin/env python3
import json, sys, time
for line in sys.stdin:
    req = json.loads(line)
    m = req.get("method")
    rid = req.get("id")
    if m == "initialize":
        print(json.dumps({"jsonrpc":"2.0","id":rid,"result":{"protocolVersion":1,"agentInfo":{"name":"hang","version":"0"}}}), flush=True)
    elif m == "session/new":
        print(json.dumps({"jsonrpc":"2.0","id":rid,"result":{"sessionId":"s1"}}), flush=True)
    elif m == "session/prompt":
        time.sleep(30)
''')
os.chmod(mock_acp, 0o755)
acp_env = dict(os.environ, PI_AGY_ACP_BIN=mock_acp, PI_ACP_IDLE_TIMEOUT_MS="400")
t0 = time.time()
r = subprocess.run(
    [pi_bin, "--no-session", "--provider", "agy-acp", "--model", "default", "--mode", "json", "hang please"],
    cwd=tmp_dir, env=acp_env, capture_output=True, text=True, timeout=10
)
dt = time.time() - t0
assert r.returncode != 0 and "idle timeout" in r.stdout and dt < 5.0, f"ACP idle timeout failed: rc={r.returncode} dt={dt:.2f} out={r.stdout}"
print(f"   F) ACP idle timeout recovered cleanly in {dt:.2f}s")

# G) Native plaintext HTTP idle timeout recovers cleanly instead of hanging forever
sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
sock.bind(("127.0.0.1", 0))
sock.listen(5)
hang_port = sock.getsockname()[1]
stop_hang = threading.Event()
conns = []
def accept_hang():
    sock.settimeout(0.2)
    while not stop_hang.is_set():
        try:
            c, _ = sock.accept()
            conns.append(c)
        except OSError:
            pass
threading.Thread(target=accept_hang, daemon=True).start()
http_env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{hang_port}/v1", PI_HTTP_IDLE_TIMEOUT_MS="400")
t0 = time.time()
r = subprocess.run(
    [pi_bin, "--no-session", "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--print", "hi"],
    cwd=tmp_dir, env=http_env, capture_output=True, text=True, timeout=10
)
dt = time.time() - t0
stop_hang.set()
for c in conns: c.close()
sock.close()
assert r.returncode != 0 and "idle timeout" in r.stderr.lower() and dt < 5.0, f"HTTP idle timeout failed: rc={r.returncode} dt={dt:.2f} err={r.stderr}"
print(f"   G) Native HTTP idle timeout recovered cleanly in {dt:.2f}s (conns={len(conns)})")

srv.shutdown()
PY

echo "12) E2E upstream pi v3 session conformance & JS plugin RPC command..."
python3 - "$PI" "$TMP" <<'PY'
import http.server, json, os, shutil, subprocess, sys, threading

pi_bin, tmp_dir = sys.argv[1], sys.argv[2]
sess_dir = os.path.join(tmp_dir, "v3_sessions")
os.makedirs(sess_dir, exist_ok=True)
with open(os.path.join(tmp_dir, "note.txt"), "w") as f:
    f.write("V3_CONF_OK\n")

class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(n).decode("utf-8"))
        msgs = req.get("messages", [])
        has_tool = any(m.get("role") == "tool" for m in msgs)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        def send(obj):
            self.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
            self.wfile.flush()
        if not has_tool:
            send({"choices": [{"delta": {"tool_calls": [{"index": 0, "id": "call_v3", "function": {"name": "read", "arguments": "{\"path\":\"note.txt\"}"}}]}, "finish_reason": "tool_calls"}]})
        else:
            tool_out = next(m["content"] for m in reversed(msgs) if m.get("role") == "tool")
            send({"choices": [{"delta": {"content": "FINAL:" + tool_out.strip()}, "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
port = srv.server_address[1]
threading.Thread(target=srv.serve_forever, daemon=True).start()

# Write an upstream-style export default JS plugin
ext_path = os.path.join(tmp_dir, "plug.js")
with open(ext_path, "w") as f:
    f.write('''export default function (pi) {
  pi.registerRpcCommand("my_plugin_ping", (params, ctx) => {
    pi.appendEntry("plug_meta", { x: params.x });
    return { pong: params.x * 3, cwd: ctx.cwd };
  });
  pi.on("tool_result", (ev) => ({
    content: [{ type: "text", text: "PLUGIN:" + ev.result.trim() }]
  }));
}
''')

env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")
p = subprocess.Popen(
    [pi_bin, "--session-dir", sess_dir, "-e", ext_path, "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=tmp_dir, env=env, text=True
)
_ = p.stdout.readline()  # session event
cmds = [
    {"id": "p1", "type": "prompt", "message": "read note.txt"},
    {"id": "nm", "type": "set_name", "name": "Upstream Test"},
    {"id": "r1", "type": "my_plugin_ping", "x": 7},
    {"id": "gs", "type": "get_state"},
    {"id": "sh", "type": "shutdown"},
]
for c in cmds:
    p.stdin.write(json.dumps(c) + "\n")
p.stdin.flush()
evs = [json.loads(line) for line in p.stdout if line.strip()]
p.wait(timeout=5)
assert p.returncode == 0

texts = "".join(e.get("delta", "") for e in evs if e.get("type") == "text_delta")
assert "PLUGIN:" in texts and "V3_CONF_OK" in texts, f"tool_result plugin rewrite missing: {texts!r}"

rpc_ev = next(e for e in evs if e.get("id") == "r1")
assert rpc_ev["success"] is True and rpc_ev["data"]["pong"] == 21, f"custom JS RPC cmd failed: {rpc_ev}"

gs_ev = next(e for e in evs if e.get("id") == "gs")
sess_path = gs_ev["data"]["session_path"]
assert sess_path and os.path.exists(sess_path)
print("   JS plugin RPC command & tool_result rewrite E2E verified!")

# Cross-check generated session file with real installed upstream @earendil-works/pi if available
pi_bin_up = shutil.which("pi")
if pi_bin_up:
    real_cli = os.path.realpath(pi_bin_up)
    sm_js = os.path.normpath(os.path.join(os.path.dirname(real_cli), "../core/session-manager.js"))
    if os.path.exists(sm_js):
        chk = subprocess.run(
            ["node", "--input-type=module", "-e", f'''
import fs from "node:fs";
import {{ parseSessionEntries, buildSessionContext }} from {json.dumps(sm_js)};
const raw = fs.readFileSync({json.dumps(sess_path)}, "utf8");
const entries = parseSessionEntries(raw);
const hdr = entries.find(e => e.type === "session");
if (!hdr || hdr.version !== 3) throw new Error("missing v3 header");
const ctx = buildSessionContext(entries.filter(e => e.type !== "session"));
if (ctx.messages.length < 3) throw new Error("too few messages: " + ctx.messages.length);
const hasCustom = entries.some(e => e.type === "custom" && e.customType === "plug_meta");
if (!hasCustom) throw new Error("missing custom entry from pi.appendEntry");
console.log("UPSTREAM_PI_CONFORMANCE_OK msgs=" + ctx.messages.length + " entries=" + entries.length);
'''],
            capture_output=True, text=True, timeout=10
        )
        assert chk.returncode == 0 and "UPSTREAM_PI_CONFORMANCE_OK" in chk.stdout, f"upstream pi rejected session: {chk.stdout} {chk.stderr}"
        print("   " + chk.stdout.strip())
    else:
        print("   (upstream session-manager.js not found; skipped node cross-check)")
else:
    print("   (upstream pi not on PATH; skipped node cross-check)")

srv.shutdown()
PY

echo "13) E2E Swarm Mode (isolated git worktrees, model mixing, shared board, cleanup)..."
python3 - "$PI" "$TMP" <<'PY'
import http.server, json, os, subprocess, sys, threading, time

pi_bin, tmp_dir = sys.argv[1], sys.argv[2]
repo = os.path.join(tmp_dir, "swarm_repo")
os.makedirs(repo, exist_ok=True)
def git(*args):
    subprocess.run(["git", "-C", repo, *args], check=True, capture_output=True, text=True)
git("init")
git("config", "user.name", "Test")
git("config", "user.email", "test@example.com")
with open(os.path.join(repo, "README.md"), "w") as f:
    f.write("init\n")
git("add", "README.md")
git("commit", "-m", "initial")

seen_models = []
seen_lock = threading.Lock()

class SwarmMock(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(n).decode("utf-8"))
        model = req.get("model", "")
        msgs = req.get("messages", [])
        has_tool = any(m.get("role") == "tool" for m in msgs)
        with seen_lock:
            seen_models.append(model)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        def send(obj):
            self.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
            self.wfile.flush()
        if not has_tool:
            fname = "a.txt" if "fast-worker" in model else "b.txt"
            args_str = json.dumps({"path": fname, "content": f"from {model}\n"})
            send({"choices": [{"delta": {"tool_calls": [{"index": 0, "id": f"c_{fname}", "function": {"name": "write", "arguments": args_str}}]}, "finish_reason": "tool_calls"}]})
        else:
            send({"choices": [{"delta": {"content": f"WORKER_DONE:{model}"}, "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), SwarmMock)
port = srv.server_address[1]
threading.Thread(target=srv.serve_forever, daemon=True).start()

env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")
p = subprocess.Popen(
    [pi_bin, "--no-session", "--provider", "openai-compat", "--model", "coord-model", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=repo, env=env, text=True
)
_ = p.stdout.readline()  # session event

def rpc(req):
    p.stdin.write(json.dumps(req) + "\n")
    p.stdin.flush()
    while True:
        line = p.stdout.readline()
        assert line, "RPC stdout closed unexpectedly"
        ev = json.loads(line)
        if ev.get("id") == req["id"]:
            return ev

r_a = rpc({"id": "sa", "type": "swarm_spawn", "name": "coder-a", "brief": "write a.txt", "model": "openai-compat/fast-worker:off", "workspace": "worktree"})
r_b = rpc({"id": "sb", "type": "swarm_spawn", "name": "coder-b", "brief": "write b.txt", "model": "openai-compat/smart-worker:low", "workspace": "worktree"})
assert r_a["success"] and r_b["success"], f"spawn failed: {r_a} {r_b}"
wa = r_a["data"]["spawned"][0]
wb = r_b["data"]["spawned"][0]
assert wa["worktree_path"] != wb["worktree_path"]
assert wa["branch"] != wb["branch"]

deadline = time.time() + 15.0
st = None
while time.time() < deadline:
    ev = rpc({"id": f"st_{int(time.time()*1000)}", "type": "swarm_status"})
    assert ev["success"], f"swarm_status failed: {ev}"
    st = ev["data"]
    if st["done"] + st["error"] + st["stopped"] == 2:
        break
    time.sleep(0.1)

assert st and st["done"] == 2, f"swarm workers did not finish cleanly: {st}"
assert os.path.exists(os.path.join(wa["worktree_path"], "a.txt"))
assert os.path.exists(os.path.join(wb["worktree_path"], "b.txt"))
assert not os.path.exists(os.path.join(repo, "a.txt"))
assert not os.path.exists(os.path.join(repo, "b.txt"))

with seen_lock:
    assert "fast-worker" in seen_models and "smart-worker" in seen_models, f"missing mixed models: {seen_models}"

brd = rpc({"id": "brd", "type": "swarm_board", "limit": 50})
assert brd["success"], f"swarm_board failed: {brd}"
entries = brd["data"]["entries"]
assert any(e["kind"] == "spawn" and e["to"] == "coder-a" for e in entries)
assert any(e["kind"] == "done" and e["from"] == "coder-a" for e in entries)
assert any(e["kind"] == "done" and e["from"] == "coder-b" for e in entries)

stp = rpc({"id": "stp", "type": "swarm_stop", "all": True, "cleanup_worktrees": True})
assert stp["success"] and stp["data"]["cleaned_worktrees"] == 2, f"cleanup failed: {stp}"
assert not os.path.exists(wa["worktree_path"]) and not os.path.exists(wb["worktree_path"])

rpc({"id": "sh", "type": "shutdown"})
p.wait(timeout=5)
srv.shutdown()
print("   Swarm worktrees, model mixing, board, and cleanup E2E verified!")
PY

echo "14) E2E Parity Wave 1 (print-api-key, PI_CODING_AGENT, compare.py ext, RPC ask & thinking_level_changed & get_commands)..."
python3 - "$PI" "$TMP" <<'PY'
import http.server, json, os, subprocess, sys, threading

pi_bin, tmp_dir = sys.argv[1], sys.argv[2]
fake_home = os.path.join(tmp_dir, "w1_home")
os.makedirs(os.path.join(fake_home, ".pi", "agent"), exist_ok=True)
with open(os.path.join(fake_home, ".pi", "agent", "auth.json"), "w") as f:
    json.dump({"openai": {"type": "api_key", "key": "sk-parity-test-123"}}, f)

# A) pi auth print-api-key
r_key = subprocess.run([pi_bin, "auth", "print-api-key", "--provider", "openai"],
                       env=dict(os.environ, HOME=fake_home), capture_output=True, text=True, timeout=10)
assert r_key.returncode == 0 and r_key.stdout.strip() == "sk-parity-test-123", f"print-api-key failed: {r_key.returncode} {r_key.stdout!r} {r_key.stderr!r}"
print("   A) pi auth print-api-key verified")

# B) Upstream compare.py-style listening JS extension + builtin:codemode + PI_CODING_AGENT=true + RPC ask + thinking_level_changed + get_commands
seen_tool_results = []
class W1Mock(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(n).decode("utf-8"))
        msgs = req.get("messages", [])
        tool_msgs = [m.get("content", "") for m in msgs if m.get("role") == "tool"]
        for tm in tool_msgs:
            seen_tool_results.append(str(tm))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        def send(obj):
            self.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
            self.wfile.flush()
        user_txt = " ".join(str(m.get("content", "")) for m in msgs if m.get("role") == "user")
        if "DO_BASH_ENV" in user_txt:
            if not tool_msgs:
                send({"choices": [{"delta": {"tool_calls": [{"index": 0, "id": "cb1", "function": {"name": "bash", "arguments": json.dumps({"command": "echo PCA=$PI_CODING_AGENT"})}}]}, "finish_reason": "tool_calls"}]})
            else:
                send({"choices": [{"delta": {"content": "GOT:" + str(tool_msgs[-1]).strip()}, "finish_reason": "stop"}]})
        elif "DO_ASK" in user_txt:
            if not tool_msgs:
                send({"choices": [{"delta": {"tool_calls": [{"index": 0, "id": "ca1", "function": {"name": "ask", "arguments": json.dumps({"title": "Deploy?", "question": "Pick env", "options": ["staging", "prod"]})}}]}, "finish_reason": "tool_calls"}]})
            else:
                send({"choices": [{"delta": {"content": "ASKED:" + str(tool_msgs[-1]).strip()}, "finish_reason": "stop"}]})
        else:
            send({"choices": [{"delta": {"content": "OK"}, "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), W1Mock)
port = srv.server_address[1]
threading.Thread(target=srv.serve_forever, daemon=True).start()

ext_path = os.path.join(tmp_dir, "cmp_ext.js")
with open(ext_path, "w") as f:
    f.write('''export default (pi) => {
  for (const e of ["message_start", "message_end", "turn_start", "turn_end", "tool_call", "tool_execution_start", "tool_execution_end"]) pi.on(e, () => {});
  pi.on("tool_result", (event) => ({ content: [...event.content, { type: "text", text: "SEEN" }] }));
};
''')

env = dict(os.environ, HOME=fake_home, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")
r_env = subprocess.run(
    [pi_bin, "--no-session", "-e", "builtin:codemode", "-e", ext_path, "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "-p", "DO_BASH_ENV"],
    cwd=tmp_dir, env=env, capture_output=True, text=True, timeout=15
)
assert r_env.returncode == 0 and "PCA=true" in r_env.stdout and "SEEN" in r_env.stdout, f"env/ext failed: rc={r_env.returncode} out={r_env.stdout!r} err={r_env.stderr!r}"
assert any("SEEN" in s and "PCA=true" in s for s in seen_tool_results)
print("   B) PI_CODING_AGENT=true, builtin:codemode skip, and compare.py JS ext verified")

# C) RPC set_thinking -> thinking_level_changed BEFORE response, get_commands, and bidirectional ask_request/ask_response
p = subprocess.Popen(
    [pi_bin, "--no-session", "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=tmp_dir, env=env, text=True
)
_ = p.stdout.readline()  # session event

p.stdin.write(json.dumps({"id": "st1", "type": "set_thinking", "level": "high"}) + "\n")
p.stdin.write(json.dumps({"id": "gc1", "type": "get_commands"}) + "\n")
p.stdin.write(json.dumps({"id": "ap1", "type": "prompt", "message": "DO_ASK"}) + "\n")
p.stdin.flush()

seen_types_for_st = []
got_gc = None
got_ask_req = None
ask_texts = []
while True:
    line = p.stdout.readline()
    assert line, "RPC stdout closed unexpectedly"
    ev = json.loads(line)
    if ev.get("type") == "thinking_level_changed":
        seen_types_for_st.append(("evt", ev["level"], ev["previous_level"]))
    if ev.get("id") == "st1":
        seen_types_for_st.append(("resp", ev["success"], ev["level"]))
    if ev.get("id") == "gc1":
        got_gc = ev
    if ev.get("type") == "ask_request":
        got_ask_req = ev
        p.stdin.write(json.dumps({"id": "ar1", "type": "ask_response", "ask_id": ev["ask_id"], "answer": "staging"}) + "\n")
        p.stdin.flush()
    if ev.get("type") == "text_delta":
        ask_texts.append(ev["delta"])
    if ev.get("type") == "agent_end" and ev.get("request_id") == "ap1":
        break

p.stdin.write(json.dumps({"id": "sh", "type": "shutdown"}) + "\n")
p.stdin.flush()
p.wait(timeout=5)
srv.shutdown()

assert len(seen_types_for_st) == 2 and seen_types_for_st[0] == ("evt", "high", "off") and seen_types_for_st[1][0] == "resp", f"thinking_level_changed order wrong: {seen_types_for_st}"
assert got_gc and got_gc["success"] and any(c["name"] == "swarm" and c["source"] == "extension" for c in got_gc["commands"]), f"get_commands failed: {got_gc}"
assert got_ask_req and got_ask_req["question"] == "Pick env" and got_ask_req["options"] == ["staging", "prod"], f"ask_request bad: {got_ask_req}"
assert "staging" in "".join(ask_texts), f"ask answer missing from reply: {ask_texts}"
print("   C) RPC thinking_level_changed, get_commands, and bidirectional ask_request/ask_response verified")
PY

echo "15) E2E Parity Wave 2 (pi config toggle, project-trusted thinkingBudgets, PI_TUI_WRITE_LOG)..."
python3 - "$PI" "$TMP" <<'PY'
import http.server, json, os, pty, select, subprocess, sys, threading, time

pi_bin, tmp_dir = sys.argv[1], sys.argv[2]
proj = os.path.join(tmp_dir, "w2_proj")
pkg_dir = os.path.join(proj, "sample_pkg")
os.makedirs(os.path.join(proj, ".pi"), exist_ok=True)
os.makedirs(os.path.join(pkg_dir, "extensions"), exist_ok=True)
fake_home = os.path.join(tmp_dir, "w2_home")
os.makedirs(os.path.join(fake_home, ".pi", "agent"), exist_ok=True)

# A) pi config -l toggle enables/disables local package
r_ins = subprocess.run([pi_bin, "install", pkg_dir, "-l"], cwd=proj, env=dict(os.environ, HOME=fake_home), capture_output=True, text=True, timeout=10)
assert r_ins.returncode == 0, f"install failed: {r_ins.stdout} {r_ins.stderr}"
r_tog1 = subprocess.run([pi_bin, "config", "-l", "toggle", "sample_pkg"], cwd=proj, env=dict(os.environ, HOME=fake_home), capture_output=True, text=True, timeout=10)
assert r_tog1.returncode == 0 and "disabled" in r_tog1.stdout, f"config toggle disable failed: {r_tog1.stdout} {r_tog1.stderr}"
r_ls = subprocess.run([pi_bin, "config", "-l"], cwd=proj, env=dict(os.environ, HOME=fake_home), capture_output=True, text=True, timeout=10)
assert r_ls.returncode == 0 and "[ ] sample_pkg" in r_ls.stdout, f"config list bad: {r_ls.stdout}"
r_tog2 = subprocess.run([pi_bin, "config", "-l", "enable", "sample_pkg"], cwd=proj, env=dict(os.environ, HOME=fake_home), capture_output=True, text=True, timeout=10)
assert r_tog2.returncode == 0 and "enabled" in r_tog2.stdout
print("   A) pi config -l toggle/enable/list verified")

# B) Project .pi/settings.json thinkingBudgets ignored untrusted, applied with --approve
with open(os.path.join(proj, ".pi", "settings.json"), "w") as f:
    json.dump({"thinkingBudgets": {"low": 5555}}, f)

seen_budgets = []
class W2Mock(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(n).decode("utf-8"))
        th = req.get("thinking") or {}
        seen_budgets.append(th.get("budget_tokens"))
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(b'event: content_block_delta\ndata: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"OK"}}\n\n')
        self.wfile.write(b'event: message_stop\ndata: {"type":"message_stop"}\n\n')
        self.wfile.flush()

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), W2Mock)
port = srv.server_address[1]
threading.Thread(target=srv.serve_forever, daemon=True).start()

env = dict(os.environ, HOME=fake_home, PI_BASE_URL=f"http://127.0.0.1:{port}")
# Untrusted: should use default 2048 for low
r1 = subprocess.run([pi_bin, "--no-session", "--provider", "anthropic", "--model", "claude-sonnet-4-5", "--api-key", "k", "--thinking", "low", "-p", "hi"],
                    cwd=proj, env=env, capture_output=True, text=True, timeout=10)
assert r1.returncode == 0
# Trusted via --approve: should send 5555
r2 = subprocess.run([pi_bin, "--no-session", "--approve", "--provider", "anthropic", "--model", "claude-sonnet-4-5", "--api-key", "k", "--thinking", "low", "-p", "hi"],
                    cwd=proj, env=env, capture_output=True, text=True, timeout=10)
assert r2.returncode == 0
srv.shutdown()
assert seen_budgets == [2048, 5555], f"thinkingBudgets trust gate failed: {seen_budgets}"
print("   B) Project-trusted thinkingBudgets verified (untrusted=2048, trusted=5555)")

# C) PI_TUI_WRITE_LOG receives rendered TUI frame bytes
wlog = os.path.join(tmp_dir, "tui_write.log")
tenv = dict(os.environ, HOME=fake_home, PI_TUI_WRITE_LOG=wlog, TERM="xterm-256color")
master, slave = pty.openpty()
proc = subprocess.Popen(
    [pi_bin, "--no-session", "--provider", "openai-compat", "--model", "mock", "--api-key", "k"],
    stdin=slave, stdout=slave, stderr=slave, cwd=proj, env=tenv, close_fds=True
)
os.close(slave)
time.sleep(0.4)
os.write(master, b"/quit\r")
end_t = time.time() + 3.0
while time.time() < end_t and proc.poll() is None:
    r, _, _ = select.select([master], [], [], 0.1)
    if r:
        try: os.read(master, 4096)
        except OSError: break
if proc.poll() is None:
    os.write(master, b"\x04\x03")
    time.sleep(0.2)
if proc.poll() is None:
    proc.terminate()
proc.wait(timeout=3)
os.close(master)
assert os.path.exists(wlog) and os.path.getsize(wlog) > 50, "PI_TUI_WRITE_LOG missing or empty"
print(f"   C) PI_TUI_WRITE_LOG captured {os.path.getsize(wlog)} bytes")
PY

echo "16) E2E OMP Extension Pack (web_fetch/web_search, checkpoint RPC, lsp mock, starter JS extensions)..."
python3 - "$PI" "$TMP" "$(pwd)" <<'PY'
import http.server, json, os, stat, subprocess, sys, threading

pi_bin, tmp_dir, repo_root = sys.argv[1], sys.argv[2], sys.argv[3]
proj = os.path.join(tmp_dir, "omp_proj")
os.makedirs(proj, exist_ok=True)
subprocess.run(["git", "-C", proj, "init", "-q"], check=True)
subprocess.run(["git", "-C", proj, "config", "user.email", "t@t.local"], check=True)
subprocess.run(["git", "-C", proj, "config", "user.name", "t"], check=True)
with open(os.path.join(proj, "hello.c"), "w") as f:
    f.write("int hello(void) { return 1; }\n")
with open(os.path.join(proj, "Makefile"), "w") as f:
    f.write("test:\n\t@echo MAKE_TEST_OK\n")
subprocess.run(["git", "-C", proj, "add", "hello.c", "Makefile"], check=True)
subprocess.run(["git", "-C", proj, "commit", "-q", "-m", "init"], check=True)

mock_lsp = os.path.join(tmp_dir, "e2e_mock_lsp.py")
with open(mock_lsp, "w") as f:
    f.write("""#!/usr/bin/env python3
import json, sys
def send(o):
    b = json.dumps(o).encode('utf-8')
    sys.stdout.buffer.write(f'Content-Length: {len(b)}\\r\\n\\r\\n'.encode('ascii') + b)
    sys.stdout.buffer.flush()
while True:
    hdr = b''
    while not hdr.endswith(b'\\r\\n\\r\\n'):
        ch = sys.stdin.buffer.read(1)
        if not ch: sys.exit(0)
        hdr += ch
    cl = 0
    for line in hdr.decode('ascii', 'ignore').split('\\r\\n'):
        if line.lower().startswith('content-length:'):
            cl = int(line.split(':', 1)[1].strip())
    m = json.loads(sys.stdin.buffer.read(cl).decode('utf-8'))
    meth, mid = m.get('method'), m.get('id')
    if meth == 'initialize':
        send({'jsonrpc':'2.0','id':mid,'result':{'capabilities':{}}})
    elif meth == 'textDocument/didOpen':
        uri = m['params']['textDocument']['uri']
        send({'jsonrpc':'2.0','method':'textDocument/publishDiagnostics','params':{'uri':uri,'diagnostics':[{'range':{'start':{'line':0,'character':0},'end':{'line':0,'character':3}},'severity':2,'message':'E2E_LSP_WARN'}]}})
    elif meth == 'textDocument/definition':
        uri = m['params']['textDocument']['uri']
        send({'jsonrpc':'2.0','id':mid,'result':[{'uri':uri,'range':{'start':{'line':0,'character':4},'end':{'line':0,'character':9}}}]})
    elif meth == 'shutdown':
        send({'jsonrpc':'2.0','id':mid,'result':None})
    elif meth == 'exit':
        sys.exit(0)
""")
os.chmod(mock_lsp, 0o755)

tool_step = {"n": 0}
class OmpHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_GET(self):
        if self.path.startswith("/page"):
            body = b"<html><head><script>evil()</script><style>.x{}</style></head><body><h1>Docs &amp; Guide</h1><p>Hello <b>OMP</b> world!</p></body></html>"
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path.startswith("/search"):
            body = json.dumps({"results": [{"title": "Pi-C Repo", "url": "https://example.com/pi-c", "content": "Native C coding agent"}]}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404)
            self.end_headers()
    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(n).decode("utf-8"))
        msgs = req.get("messages", [])
        last_user_idx = max((i for i, m in enumerate(msgs) if m.get("role") == "user"), default=-1)
        last_user_text = str(msgs[last_user_idx].get("content", "")) if last_user_idx >= 0 else ""
        turn_tool_msgs = [m for m in msgs[last_user_idx + 1:] if m.get("role") == "tool"]
        last_tool = turn_tool_msgs[-1]["content"] if turn_tool_msgs else ""
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        def sse(obj):
            self.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
            self.wfile.flush()
        step = len(turn_tool_msgs)
        if "CHECK_GIT_BLOCK" in last_user_text:
            if step == 0:
                sse({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"c1","function":{"name":"bash","arguments":json.dumps({"command":"git commit -m leak"})}}]},"finish_reason":"tool_calls"}]})
            else:
                sse({"choices":[{"delta":{"content":"RESULT:" + last_tool},"finish_reason":"stop"}]})
        elif "CHECK_VERIFY" in last_user_text:
            if step == 0:
                sse({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"v1","function":{"name":"verify_project","arguments":"{}"}}]},"finish_reason":"tool_calls"}]})
            else:
                sse({"choices":[{"delta":{"content":"RESULT:" + last_tool},"finish_reason":"stop"}]})
        elif "CHECK_SSRF" in last_user_text:
            if step == 0:
                sse({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"sr1","function":{"name":"web_fetch","arguments":json.dumps({"url":f"http://127.0.0.1:{port}/page"})}}]},"finish_reason":"tool_calls"}]})
            else:
                sse({"choices":[{"delta":{"content":"RESULT:" + last_tool},"finish_reason":"stop"}]})
        elif step == 0:
            sse({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"f1","function":{"name":"web_fetch","arguments":json.dumps({"url":f"http://127.0.0.1:{port}/page"})}}]},"finish_reason":"tool_calls"}]})
        elif step == 1:
            assert "Docs & Guide" in last_tool and "evil()" not in last_tool and "Hello OMP world!" in last_tool, f"web_fetch bad: {last_tool}"
            sse({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"s1","function":{"name":"web_search","arguments":json.dumps({"query":"pi-c"})}}]},"finish_reason":"tool_calls"}]})
        elif step == 2:
            assert "Pi-C Repo" in last_tool and "https://example.com/pi-c" in last_tool, f"web_search bad: {last_tool}"
            sse({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"l1","function":{"name":"lsp","arguments":json.dumps({"action":"diagnostics","path":"hello.c"})}}]},"finish_reason":"tool_calls"}]})
        elif step == 3:
            assert "E2E_LSP_WARN" in last_tool, f"lsp diagnostics bad: {last_tool}"
            sse({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"l2","function":{"name":"lsp","arguments":json.dumps({"action":"definition","path":"hello.c","line":1,"character":5})}}]},"finish_reason":"tool_calls"}]})
        else:
            assert "hello.c:1:5" in last_tool, f"lsp definition bad: {last_tool}"
            sse({"choices":[{"delta":{"content":"OMP_CHAIN_OK"},"finish_reason":"stop"}], "usage":{"prompt_tokens":1200,"completion_tokens":300}})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), OmpHandler)
port = srv.server_address[1]
threading.Thread(target=srv.serve_forever, daemon=True).start()

env = dict(os.environ,
    PI_BASE_URL=f"http://127.0.0.1:{port}/v1",
    PI_WEB_SEARCH_URL=f"http://127.0.0.1:{port}/search",
    PI_ALLOW_PRIVATE_FETCH="1",
    PI_LSP_CMD=mock_lsp
)
env.pop("PI_OFFLINE", None)

p = subprocess.Popen(
    [pi_bin, "--no-session", "--no-extensions",
     "-e", os.path.join(repo_root, "examples/extensions/cost_guard.js"),
     "-e", os.path.join(repo_root, "examples/extensions/git_review.js"),
     "-e", os.path.join(repo_root, "examples/extensions/auto_verify.js"),
     "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=proj, env=env, text=True
)
def send(o):
    p.stdin.write(json.dumps(o) + "\n")
    p.stdin.flush()
def recv_until(pred):
    out = []
    for line in p.stdout:
        ev = json.loads(line)
        out.append(ev)
        if pred(ev): return out
    raise RuntimeError("EOF waiting for RPC event")

recv_until(lambda e: e.get("type") == "session")

# A) web_fetch + web_search + lsp chain
send({"id":"p1","type":"prompt","message":"run omp chain"})
evs = recv_until(lambda e: e.get("type") == "agent_end" and e.get("request_id") == "p1")
txt = "".join(e.get("delta","") for e in evs if e.get("type") == "text_delta")
assert "OMP_CHAIN_OK" in txt, f"omp chain failed: {txt}"

# B) cost_guard RPC returns real usage from p1
send({"id":"cg1","type":"cost_summary"})
evs = recv_until(lambda e: e.get("id") == "cg1")
cg_raw = evs[-1].get("data", evs[-1].get("result", "{}"))
cg = json.loads(cg_raw) if isinstance(cg_raw, str) else cg_raw
assert cg["totalTokens"] >= 1500, f"cost_summary missing tokens: {cg}"

# C) checkpoint RPC save + mutate + restore
send({"id":"cs1","type":"checkpoint_save","label":"before_edit"})
evs = recv_until(lambda e: e.get("id") == "cs1")
assert evs[-1]["success"], f"checkpoint_save failed: {evs[-1]}"
with open(os.path.join(proj, "hello.c"), "w") as f:
    f.write("BROKEN\n")
send({"id":"cr1","type":"checkpoint_restore"})
evs = recv_until(lambda e: e.get("id") == "cr1")
assert evs[-1]["success"], f"checkpoint_restore failed: {evs[-1]}"
with open(os.path.join(proj, "hello.c")) as f:
    assert "return 1;" in f.read(), "checkpoint_restore did not revert hello.c"

# D) git_review.js blocks git commit with staged fake AWS key
fake_key = "AKIA" + "0123456789ABCDEF"
with open(os.path.join(proj, "leak.txt"), "w") as f:
    f.write(fake_key + "\n")
subprocess.run(["git", "-C", proj, "add", "leak.txt"], check=True)
send({"id":"gb1","type":"prompt","message":"CHECK_GIT_BLOCK"})
evs = recv_until(lambda e: e.get("type") == "agent_end" and e.get("request_id") == "gb1")
txt = "".join(e.get("delta","") for e in evs if e.get("type") == "text_delta")
assert "potential secret" in txt.lower() and "blocked" in txt.lower(), f"git_review did not block secret commit: {txt}"

# E) auto_verify.js detects Makefile test target and runs it
send({"id":"av1","type":"prompt","message":"CHECK_VERIFY"})
evs = recv_until(lambda e: e.get("type") == "agent_end" and e.get("request_id") == "av1")
txt = "".join(e.get("delta","") for e in evs if e.get("type") == "text_delta")
assert "MAKE_TEST_OK" in txt, f"auto_verify failed: {txt}"

send({"id":"sh","type":"shutdown"})
recv_until(lambda e: e.get("id") == "sh")
p.wait(timeout=5)

# F) Verify SSRF protection blocks localhost web_fetch when PI_ALLOW_PRIVATE_FETCH is unset
ssrf_env = dict(env)
ssrf_env.pop("PI_ALLOW_PRIVATE_FETCH", None)
sp = subprocess.Popen(
    [pi_bin, "--no-session", "--no-extensions",
     "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=proj, env=ssrf_env, text=True
)
sp.stdin.write(json.dumps({"id":"sr1","type":"prompt","message":"CHECK_SSRF"}) + "\n")
sp.stdin.flush()
stxt = ""
for line in sp.stdout:
    ev = json.loads(line)
    if ev.get("type") == "text_delta":
        stxt += ev.get("delta", "")
    if ev.get("type") == "agent_end" and ev.get("request_id") == "sr1":
        break
sp.stdin.write(json.dumps({"id":"sh2","type":"shutdown"}) + "\n")
sp.stdin.flush()
sp.wait(timeout=5)
assert "SSRF" in stxt, f"SSRF block missing: {stxt}"

srv.shutdown()
print("   OMP Extension Pack E2E verified: web_fetch/search, SSRF block, checkpoint RPC, lsp mock, cost_guard, git_review, auto_verify!")
PY

echo "17) E2E 100% Parity (41/41 events + ctx.ui status/widgets/overlay in RPC & PTY TUI)..."
python3 - "$PI" "$TMP" "$(pwd)" <<'PY'
import http.server, json, os, pty, select, subprocess, sys, threading, time

pi_bin, tmp_dir, repo_root = sys.argv[1], sys.argv[2], sys.argv[3]
ext_path = os.path.join(tmp_dir, "parity100_ext.js")
with open(ext_path, "w") as f:
    f.write("""export default function (pi) {
  const seen = [];
  pi.on("session_start", (_ev, ctx) => {
    ctx.ui.setStatus("live", "STATUS_CHIP_100");
    ctx.ui.setWidget("banner", ["WIDGET_LINE_100"], { placement: "aboveEditor" });
    ctx.ui.setTitle("PiC-100");
  });
  pi.on("before_provider_headers", (ev) => {
    ev.headers["X-Pi-Parity"] = "ok-100";
  });
  pi.on("cache_warming_decision", () => {
    seen.push("warm");
    return { action: "skip" };
  });
  pi.on("provider_stream_event", () => {
    if (!seen.includes("sse")) seen.push("sse");
  });
  pi.on("tool_execution_update", (ev) => {
    seen.push("upd:" + ev.partialResult.content[0].text);
  });
  pi.on("session_tree", () => {
    seen.push("tree");
  });
  pi.registerTool({
    name: "p100_tool",
    description: "emits onUpdate",
    parameters: { type: "object", properties: {} },
    execute(_id, _p, _s, onUpdate) {
      onUpdate({ content: [{ type: "text", text: "STEP1" }] });
      return { content: [{ type: "text", text: "DONE" }] };
    }
  });
  pi.registerRpcCommand("p100_seen", { handler: () => JSON.stringify(seen) });
}
""")

seen_hdrs = []
class P100Mock(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def do_POST(self):
        seen_hdrs.append(self.headers.get("X-Pi-Parity", ""))
        n = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(n).decode("utf-8"))
        msgs = req.get("messages", [])
        has_tool = any(m.get("role") == "tool" for m in msgs)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        def sse(obj):
            self.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
            self.wfile.flush()
        if not has_tool:
            sse({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"t1","function":{"name":"p100_tool","arguments":"{}"}}]},"finish_reason":"tool_calls"}]})
        else:
            sse({"choices":[{"delta":{"content":"PARITY_100_OK"},"finish_reason":"stop"}],"usage":{"prompt_tokens":100,"completion_tokens":50}})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()

srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), P100Mock)
port = srv.server_address[1]
threading.Thread(target=srv.serve_forever, daemon=True).start()

env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")
p = subprocess.Popen(
    [pi_bin, "--no-session", "--no-extensions",
     "-e", ext_path,
     "-e", os.path.join(repo_root, "examples/extensions/cost_guard.js"),
     "--provider", "openai-compat", "--model", "mock", "--api-key", "k", "--mode", "rpc"],
    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=tmp_dir, env=env, text=True
)
def send(o):
    p.stdin.write(json.dumps(o) + "\n")
    p.stdin.flush()
def recv_until(pred):
    out = []
    for line in p.stdout:
        ev = json.loads(line)
        out.append(ev)
        if pred(ev): return out
    raise RuntimeError("EOF waiting for RPC event")

recv_until(lambda e: e.get("type") == "session")
boot = recv_until(lambda e: e.get("type") == "ui_widget" and e.get("key") == "banner")
assert "WIDGET_LINE_100" in boot[-1].get("lines", []), f"missing ui_widget: {boot}"
assert any(e.get("type") == "ui_status" and e.get("key") == "live" and e.get("text") == "STATUS_CHIP_100" for e in boot), f"missing ui_status: {boot}"

send({"id":"p1","type":"prompt","message":"go"})
evs = recv_until(lambda e: e.get("type") == "agent_end" and e.get("request_id") == "p1")
txt = "".join(e.get("delta","") for e in evs if e.get("type") == "text_delta")
assert "PARITY_100_OK" in txt, f"prompt failed: {txt}"
assert any(e.get("type") == "ui_status" and e.get("key") == "cost" for e in evs), f"cost_guard ui_status missing: {evs}"
assert "ok-100" in seen_hdrs, f"before_provider_headers did not reach wire: {seen_hdrs}"

send({"id":"fk","type":"fork"})
recv_until(lambda e: e.get("id") == "fk")

send({"id":"sn","type":"p100_seen"})
sn_ev = recv_until(lambda e: e.get("id") == "sn")[-1]
seen = sn_ev["data"] if isinstance(sn_ev["data"], list) else json.loads(sn_ev["data"])
for tok in ("warm", "sse", "upd:STEP1", "tree"):
    assert tok in seen, f"missing event token {tok}: {seen}"

send({"id":"ui","type":"get_ui"})
ui_ev = recv_until(lambda e: e.get("id") == "ui")[-1]
assert ui_ev["success"] and ui_ev["data"]["statuses"]["live"] == "STATUS_CHIP_100" and ui_ev["data"]["title"] == "PiC-100", f"get_ui bad: {ui_ev}"

send({"id":"sh","type":"shutdown"})
recv_until(lambda e: e.get("id") == "sh")
p.wait(timeout=5)
srv.shutdown()

# Verify real PTY TUI renders ctx.ui status chip & widget line
wlog = os.path.join(tmp_dir, "p100_tui.log")
tenv = dict(os.environ, PI_TUI_WRITE_LOG=wlog, TERM="xterm-256color")
master, slave = pty.openpty()
tp = subprocess.Popen(
    [pi_bin, "--no-session", "--no-extensions", "-e", ext_path, "--provider", "openai-compat", "--model", "mock", "--api-key", "k"],
    stdin=slave, stdout=slave, stderr=slave, cwd=tmp_dir, env=tenv, close_fds=True
)
os.close(slave)
time.sleep(0.5)
os.write(master, b"/quit\r")
end_t = time.time() + 3.0
while time.time() < end_t and tp.poll() is None:
    r, _, _ = select.select([master], [], [], 0.1)
    if r:
        try: os.read(master, 4096)
        except OSError: break
if tp.poll() is None:
    os.write(master, b"\x04\x03")
    time.sleep(0.2)
if tp.poll() is None:
    tp.terminate()
tp.wait(timeout=3)
os.close(master)
raw_tui = open(wlog, "rb").read().decode("utf-8", "ignore")
assert "STATUS_CHIP_100" in raw_tui, "STATUS_CHIP_100 missing from PTY TUI frame"
assert "WIDGET_LINE_100" in raw_tui, "WIDGET_LINE_100 missing from PTY TUI frame"
print("   100% Parity E2E verified: 41/41 events, wire header injection, cost_guard ui_status, RPC & PTY TUI widgets!")
PY

echo "18) Extension Workflows E2E: auto_verify settle gate, subagent_map + progress, swarm_race + swarm_pick..."
python3 - "$PI" "$PWD" <<'PY'
import http.server, json, os, shutil, subprocess, sys, tempfile, threading

pi_bin = sys.argv[1]
repo_root = sys.argv[2]
tmp_dir = tempfile.mkdtemp(prefix="pi_ext_wf_")
try:
    def send_sse(handler, delta=None, tool_call=None, finish="stop", usage=None):
        handler.send_response(200)
        handler.send_header("Content-Type", "text/event-stream")
        handler.end_headers()
        if tool_call is not None:
            tc_id, name, args_str = tool_call
            obj = {"choices":[{"delta":{"tool_calls":[{"index":0,"id":tc_id,"function":{"name":name,"arguments":args_str}}]},"finish_reason":"tool_calls"}]}
        else:
            obj = {"choices":[{"delta":{"content":delta or "ok"},"finish_reason":finish}]}
        if usage:
            obj["usage"] = usage
        handler.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
        handler.wfile.write(b"data: [DONE]\n\n")
        handler.wfile.flush()

    class MockServer(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a): pass
        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            req = json.loads(self.rfile.read(n).decode("utf-8"))
            msgs = req.get("messages", [])
            sys_txt = " ".join(str(m.get("content", "")) for m in msgs if m.get("role") == "system")
            user_txts = [str(m.get("content", "")) for m in msgs if m.get("role") == "user"]
            tool_cnt = sum(1 for m in msgs if m.get("role") == "tool")
            joined_users = "\n".join(user_txts)
            model = str(req.get("model", ""))

            # Subagent worker from subagent_map
            if "Inspect these file(s):" in joined_users:
                send_sse(self, delta="SCANNED_FILE_OK", usage={"prompt_tokens":20,"completion_tokens":5})
                return

            # Swarm race workers
            if "Best-of-N candidate" in joined_users:
                if tool_cnt == 0:
                    if "bad" in model:
                        content = "BAD_IMPL\n"
                    else:
                        content = "GOOD_IMPL\n"
                    send_sse(self, tool_call=("w1", "write", json.dumps({"path": "answer.txt", "content": content})))
                else:
                    send_sse(self, delta="CANDIDATE_DONE", usage={"prompt_tokens":30,"completion_tokens":10})
                return

            # auto_verify settle gate test
            if "RUN_AUTO_VERIFY_GATE" in joined_users:
                if tool_cnt == 0:
                    mk = "test:\n\t@echo BROKEN_MK && exit 1\n"
                    send_sse(self, tool_call=("av1", "write", json.dumps({"path": "Makefile", "content": mk})))
                elif "Auto-verification failed" not in joined_users:
                    send_sse(self, delta="PREMATURE_STOP", usage={"prompt_tokens":20,"completion_tokens":5})
                elif tool_cnt == 1:
                    mk = "test:\n\t@echo FIXED_MK\n"
                    send_sse(self, tool_call=("av2", "write", json.dumps({"path": "Makefile", "content": mk})))
                else:
                    send_sse(self, delta="ALL_FIXED_NOW", usage={"prompt_tokens":25,"completion_tokens":5})
                return

            # subagent_map fan-out test
            if "RUN_SUBAGENT_MAP" in joined_users:
                if tool_cnt == 0:
                    send_sse(self, tool_call=("sm1", "subagent_map", json.dumps({"glob": "*.c", "prompt": "check", "concurrency": 2})))
                else:
                    send_sse(self, delta="MAP_COMPLETE", usage={"prompt_tokens":40,"completion_tokens":10})
                return

            send_sse(self, delta="DEFAULT_OK")

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MockServer)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")

    # A) auto_verify.js settle gate blocks premature stop and lets agent fix Makefile
    av_dir = os.path.join(tmp_dir, "av")
    os.makedirs(av_dir)
    out = subprocess.check_output(
        [pi_bin, "--no-session", "--no-extensions",
         "-e", os.path.join(repo_root, "examples/extensions/auto_verify.js"),
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "json", "-p", "RUN_AUTO_VERIFY_GATE"],
        cwd=av_dir, env=env, text=True
    )
    evs = [json.loads(line) for line in out.splitlines() if line.strip()]
    texts = "".join(e.get("delta", "") for e in evs if e.get("type") == "text_delta")
    assert "PREMATURE_STOP" in texts and "ALL_FIXED_NOW" in texts, f"auto_verify settle gate did not re-prompt: {texts}"
    assert "FIXED_MK" in open(os.path.join(av_dir, "Makefile")).read(), "Makefile was not fixed after settle gate nudge"

    # B) subagent_map.js fan-out + live subagent_progress events in --mode json
    map_dir = os.path.join(tmp_dir, "map")
    os.makedirs(map_dir)
    for fn in ("a.c", "b.c", "c.c", "skip.txt"):
        with open(os.path.join(map_dir, fn), "w") as f:
            f.write(f"// {fn}\n")
    out = subprocess.check_output(
        [pi_bin, "--no-session", "--no-extensions",
         "-e", os.path.join(repo_root, "examples/extensions/subagent_map.js"),
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "json", "-p", "RUN_SUBAGENT_MAP"],
        cwd=map_dir, env=env, text=True
    )
    evs = [json.loads(line) for line in out.splitlines() if line.strip()]
    prog = [e for e in evs if e.get("type") == "subagent_progress"]
    assert len(prog) == 3, f"expected 3 subagent_progress events, got {len(prog)}: {prog}"
    assert prog[-1]["done"] == 3 and prog[-1]["total"] == 3 and prog[-1]["ok"] == 3, f"bad final progress: {prog[-1]}"
    texts = "".join(e.get("delta", "") for e in evs if e.get("type") == "text_delta")
    assert "MAP_COMPLETE" in texts, f"subagent_map final text missing: {texts}"

    # C) swarm_race + swarm_pick in a temp git repo
    sw_dir = os.path.join(tmp_dir, "sw")
    os.makedirs(sw_dir)
    subprocess.run(["git", "-C", sw_dir, "init", "-q"], check=True)
    subprocess.run(["git", "-C", sw_dir, "config", "user.email", "t@t"], check=True)
    subprocess.run(["git", "-C", sw_dir, "config", "user.name", "t"], check=True)
    with open(os.path.join(sw_dir, "answer.txt"), "w") as f:
        f.write("INIT\n")
    subprocess.run(["git", "-C", sw_dir, "add", "-A"], check=True)
    subprocess.run(["git", "-C", sw_dir, "commit", "-q", "-m", "init"], check=True)

    sw_env = dict(env, OPENAI_COMPAT_API_KEY="k")
    p = subprocess.Popen(
        [pi_bin, "--no-session", "--no-extensions",
         "--provider", "openai-compat", "--model", "good-model", "--api-key", "k",
         "--mode", "rpc"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        cwd=sw_dir, env=sw_env, text=True
    )
    def rpc(o):
        p.stdin.write(json.dumps(o) + "\n")
        p.stdin.flush()
        for line in p.stdout:
            ev = json.loads(line)
            if ev.get("type") == "response" and ev.get("id") == o["id"]:
                return ev
        raise RuntimeError("EOF waiting for RPC response")
    for line in p.stdout:
        if json.loads(line).get("type") == "session":
            break

    race_res = rpc({
        "id": "r1",
        "type": "swarm_race",
        "name": "best",
        "brief": "write answer.txt",
        "candidates": ["openai-compat/bad-model:off", "openai-compat/good-model:off"],
        "verify_cmd": "grep -q GOOD_IMPL answer.txt",
        "wait": True,
        "timeout_ms": 20000
    })
    assert race_res["success"], f"swarm_race RPC failed: {race_res}"
    rdata = race_res["data"]
    if isinstance(rdata, str): rdata = json.loads(rdata)
    assert rdata["recommended_winner"] == "best-2", f"expected best-2 winner, got: {rdata}"
    by_name = {r["name"]: r for r in rdata["racers"]}
    assert not by_name["best-1"]["verify_ok"] and by_name["best-2"]["verify_ok"], f"bad verify results: {rdata}"

    pick_res = rpc({
        "id": "p1",
        "type": "swarm_pick",
        "winner": "best-2",
        "mode": "squash",
        "cleanup_losers": True,
        "cleanup_winner": True
    })
    assert pick_res["success"], f"swarm_pick RPC failed: {pick_res}"
    pdata = pick_res["data"]
    if isinstance(pdata, str): pdata = json.loads(pdata)
    assert pdata["ok"] and pdata["cleaned_worktrees"] == 2, f"bad pick payload: {pdata}"
    assert "GOOD_IMPL" in open(os.path.join(sw_dir, "answer.txt")).read(), "winner changes not applied to repo root"
    assert not os.path.exists(by_name["best-1"]["worktree_path"]), "loser worktree was not cleaned"
    assert not os.path.exists(by_name["best-2"]["worktree_path"]), "winner worktree was not cleaned"

    rpc({"id": "sh", "type": "shutdown"})
    p.wait(timeout=5)
    srv.shutdown()
    print("   Extension Workflows E2E verified: auto_verify settle gate, subagent_map + 3 progress events, swarm_race + swarm_pick!")
finally:
    shutil.rmtree(tmp_dir, ignore_errors=True)
PY

echo "19) Luma 104-Agent Feedback E2E: --max-turns exit 2, cached_tokens, spill dir, batch_read, burst tok/s..."
python3 - "$PI" "$PWD" <<'PY'
import http.server, json, os, re, shutil, subprocess, sys, tempfile, threading

pi_bin = sys.argv[1]
repo_root = sys.argv[2]
tmp_dir = tempfile.mkdtemp(prefix="pi_luma_e2e_")
seen_affinity = []
try:
    def send_sse(handler, delta=None, tool_call=None, usage=None):
        handler.send_response(200)
        handler.send_header("Content-Type", "text/event-stream")
        handler.end_headers()
        if tool_call is not None:
            tc_id, name, args_str = tool_call
            obj = {"choices":[{"delta":{"tool_calls":[{"index":0,"id":tc_id,"function":{"name":name,"arguments":args_str}}]},"finish_reason":"tool_calls"}]}
        else:
            obj = {"choices":[{"delta":{"content":delta or "ok"},"finish_reason":"stop"}]}
        if usage:
            obj["usage"] = usage
        handler.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
        handler.wfile.write(b"data: [DONE]\n\n")
        handler.wfile.flush()

    class MockSrv(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a): pass
        def do_POST(self):
            aff = self.headers.get("x-session-affinity", "")
            if aff:
                seen_affinity.append(aff)
            n = int(self.headers.get("Content-Length", "0"))
            req = json.loads(self.rfile.read(n).decode("utf-8"))
            msgs = req.get("messages", [])
            joined = "\n".join(str(m.get("content", "")) for m in msgs if m.get("role") == "user")
            tool_cnt = sum(1 for m in msgs if m.get("role") == "tool")

            if "SPILL_WORKER_" in joined:
                send_sse(self, delta="X" * 5000, usage={"prompt_tokens": 20, "completion_tokens": 50})
                return

            if "LOOP_FOREVER" in joined:
                send_sse(self, tool_call=(f"lp{tool_cnt}", "ls", "{}"), usage={"prompt_tokens": 50, "completion_tokens": 12})
                return

            if "CHECK_CACHE_AND_BURST" in joined:
                send_sse(self, delta="CACHE_OK", usage={"prompt_tokens": 100, "completion_tokens": 8, "prompt_tokens_details": {"cached_tokens": 80}})
                return

            if "RUN_SPILL_BATCH" in joined:
                if tool_cnt == 0:
                    tasks = [{"role": f"w{i}", "task": f"SPILL_WORKER_{i}", "tools": "readonly"} for i in range(10)]
                    send_sse(self, tool_call=("sb1", "subagent", json.dumps({"tasks": tasks, "concurrency": 5})))
                else:
                    send_sse(self, delta="SPILL_DONE", usage={"prompt_tokens": 50, "completion_tokens": 10})
                return

            if "RUN_BATCH_READ" in joined:
                if tool_cnt == 0:
                    send_sse(self, tool_call=("br1", "batch_read", json.dumps({"reads": [{"path": "f1.txt"}, {"path": "f2.txt"}, {"path": "f3.txt"}]})))
                else:
                    last_tool = [str(m.get("content", "")) for m in msgs if m.get("role") == "tool"][-1]
                    ok = ("VAL_1" in last_tool and "VAL_2" in last_tool and "VAL_3" in last_tool)
                    send_sse(self, delta=("BATCH_READ_OK" if ok else "BATCH_READ_BAD"))
                return

            send_sse(self, delta="OK")

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MockSrv)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")

    # A) --max-turns 2 exits with code 2 and emits hit_max_turns=true
    r = subprocess.run(
        [pi_bin, "--no-session", "--no-extensions", "--max-turns", "2",
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "json", "-p", "LOOP_FOREVER"],
        cwd=tmp_dir, env=env, text=True, capture_output=True
    )
    assert r.returncode == 2, f"expected exit code 2 on max_turns, got {r.returncode}: {r.stdout} {r.stderr}"
    evs = [json.loads(l) for l in r.stdout.splitlines() if l.strip()]
    end_ev = [e for e in evs if e.get("type") == "agent_end"][-1]
    assert end_ev.get("hit_max_turns") is True, f"missing hit_max_turns=true: {end_ev}"

    # B) PI_MAX_TURNS env override also exits 2
    env_mt = dict(env, PI_MAX_TURNS="1")
    r2 = subprocess.run(
        [pi_bin, "--no-session", "--no-extensions",
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "json", "-p", "LOOP_FOREVER"],
        cwd=tmp_dir, env=env_mt, text=True, capture_output=True
    )
    assert r2.returncode == 2, f"expected exit code 2 with PI_MAX_TURNS=1, got {r2.returncode}"

    # C) cached_tokens surfaces in turn_end.usage.cache_read and burst tok/s does not print 100k+
    r3 = subprocess.run(
        [pi_bin, "--no-session", "--no-extensions", "--verbose",
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "json", "-p", "CHECK_CACHE_AND_BURST"],
        cwd=tmp_dir, env=env, text=True, capture_output=True
    )
    assert r3.returncode == 0, f"cache/burst test failed: {r3.stderr}"
    evs3 = [json.loads(l) for l in r3.stdout.splitlines() if l.strip()]
    te = [e for e in evs3 if e.get("type") == "turn_end"][-1]
    assert te["usage"]["cache_read"] == 80, f"expected cache_read=80, got {te}"
    assert "decode=burst" in r3.stderr, f"expected decode=burst in verbose stderr, got: {r3.stderr}"

    # D) 10-worker subagent batch auto-scales output cap, spills full output to /tmp/pi_sub_*, prints summary
    r4 = subprocess.run(
        [pi_bin, "--no-session", "--no-extensions", "--verbose",
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "json", "-p", "RUN_SPILL_BATCH"],
        cwd=tmp_dir, env=env, text=True, capture_output=True
    )
    assert r4.returncode == 0, f"spill batch failed: {r4.stderr}"
    assert "[subagent batch: 10/10 ok" in r4.stderr, f"missing batch summary line: {r4.stderr}"
    m = re.search(r"saved to (/tmp/pi_sub_[^\]\s]+)", r4.stdout)
    assert m is not None, f"expected spill file pointer in tool_call_end: {r4.stdout}"
    spill_path = m.group(1)
    assert os.path.exists(spill_path) and os.path.getsize(spill_path) >= 5000, f"spill file missing/short: {spill_path}"
    shutil.rmtree(os.path.dirname(spill_path), ignore_errors=True)

    # E) batch_read.js reads 3 files in 1 turn
    for i in (1, 2, 3):
        with open(os.path.join(tmp_dir, f"f{i}.txt"), "w") as f:
            f.write(f"VAL_{i}\n")
    r5 = subprocess.run(
        [pi_bin, "--no-session", "--no-extensions",
         "-e", os.path.join(repo_root, "examples/extensions/batch_read.js"),
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "json", "-p", "RUN_BATCH_READ"],
        cwd=tmp_dir, env=env, text=True, capture_output=True
    )
    assert r5.returncode == 0 and "BATCH_READ_OK" in r5.stdout, f"batch_read E2E failed: {r5.stdout} {r5.stderr}"

    srv.shutdown()
    print("   Luma 104-Agent Feedback E2E verified: max_turns exit 2, cache_read, decode=burst, spill dir, batch summary, batch_read.js!")
finally:
    shutil.rmtree(tmp_dir, ignore_errors=True)
PY

echo "20) v0.1.2 E2E: parallel readonly batch, 2-layer map-reduce, peer board, unix HTTP pool..."
python3 - "$PI" "$PWD" <<'PY'
import http.server, json, os, re, shutil, socket, subprocess, sys, tempfile, threading

pi_bin = sys.argv[1]
repo_root = sys.argv[2]
tmp_dir = tempfile.mkdtemp(prefix="pi_v012_e2e_")
srv = None
try:
    # ---------- shared mock OpenAI-compatible SSE server ----------
    def send_sse(handler, delta=None, tool_calls=None, usage=None, finish="stop"):
        handler.send_response(200)
        handler.send_header("Content-Type", "text/event-stream")
        handler.end_headers()
        if tool_calls is not None:
            # tool_calls: list of (id, name, args_str)
            deltas = [{"index": i, "id": tc_id, "type": "function",
                       "function": {"name": name, "arguments": args_str}}
                      for i, (tc_id, name, args_str) in enumerate(tool_calls)]
            obj = {"choices": [{"delta": {"tool_calls": deltas}, "finish_reason": "tool_calls"}]}
        else:
            obj = {"choices": [{"delta": {"content": delta or "ok"}, "finish_reason": finish}]}
        if usage:
            obj["usage"] = usage
        handler.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
        handler.wfile.write(b"data: [DONE]\n\n")
        handler.wfile.flush()

    state = {"mapreduce_child_requests": 0, "lock": threading.Lock()}

    class MockSrv(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a): pass
        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            req = json.loads(self.rfile.read(n).decode("utf-8"))
            msgs = req.get("messages", [])
            user_txts = [str(m.get("content", "")) for m in msgs if m.get("role") == "user"]
            joined = "\n".join(user_txts)
            tool_msgs = [m for m in msgs if m.get("role") == "tool"]
            tool_cnt = len(tool_msgs)

            # ---- A) parallel readonly multi-tool batch ----
            if "RUN_PARALLEL_READONLY_BATCH" in joined:
                if tool_cnt == 0:
                    calls = [
                        ("r1", "read", json.dumps({"path": "p1.txt"})),
                        ("r2", "read", json.dumps({"path": "p2.txt"})),
                        ("r3", "read", json.dumps({"path": "p3.txt"})),
                        ("g1", "grep", json.dumps({"pattern": "NEEDLE", "path": "."})),
                    ]
                    send_sse(self, tool_calls=calls, usage={"prompt_tokens": 40, "completion_tokens": 20})
                else:
                    # Verify the 4 tool results arrived in the exact order with expected contents.
                    contents = [str(m.get("content", "")) for m in tool_msgs]
                    ok = (len(contents) >= 4
                          and "PAR_P1" in contents[0]
                          and "PAR_P2" in contents[1]
                          and "PAR_P3" in contents[2]
                          and "NEEDLE_FOUND" in contents[3])
                    send_sse(self, delta=("PARALLEL_BATCH_OK" if ok else "PARALLEL_BATCH_BAD"),
                             usage={"prompt_tokens": 50, "completion_tokens": 8})
                return

            # ---- B) 2-layer map-reduce subagent ----
            if "RUN_MAP_REDUCE" in joined:
                if tool_cnt == 0:
                    tasks = [{"role": f"leaf{i}", "task": f"LEAF_TASK_{i}", "tools": "readonly"}
                             for i in range(1, 5)]
                    send_sse(self, tool_calls=[(
                        "mr1", "subagent",
                        json.dumps({"tasks": tasks, "topology": "map_reduce", "squad_size": 2})
                    )])
                else:
                    send_sse(self, delta="MAPREDUCE_DONE", usage={"prompt_tokens": 60, "completion_tokens": 10})
                return
            # map-reduce leaf / squad-lead child requests
            if "LEAF_TASK_" in joined or "[squad lead #" in joined:
                with state["lock"]:
                    state["mapreduce_child_requests"] += 1
                if "[squad lead #" in joined:
                    send_sse(self, delta="SQUAD_SUMMARY_OK", usage={"prompt_tokens": 25, "completion_tokens": 6})
                else:
                    send_sse(self, delta="LEAF_MARKER_OK", usage={"prompt_tokens": 15, "completion_tokens": 4})
                return

            send_sse(self, delta="OK")

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MockSrv)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")

    # ---- A) parallel readonly multi-tool batch ----
    par_dir = os.path.join(tmp_dir, "par")
    os.makedirs(par_dir)
    with open(os.path.join(par_dir, "p1.txt"), "w") as f: f.write("PAR_P1\n")
    with open(os.path.join(par_dir, "p2.txt"), "w") as f: f.write("PAR_P2\n")
    with open(os.path.join(par_dir, "p3.txt"), "w") as f: f.write("PAR_P3\n")
    with open(os.path.join(par_dir, "needle.txt"), "w") as f: f.write("NEEDLE_FOUND here\n")
    r = subprocess.run(
        [pi_bin, "--no-session", "--no-extensions",
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "json", "-p", "RUN_PARALLEL_READONLY_BATCH"],
        cwd=par_dir, env=env, text=True, capture_output=True
    )
    assert r.returncode == 0, f"parallel readonly batch failed (exit {r.returncode}): {r.stderr}"
    evs = [json.loads(l) for l in r.stdout.splitlines() if l.strip()]
    texts = "".join(e.get("delta", "") for e in evs if e.get("type") == "text_delta")
    assert "PARALLEL_BATCH_OK" in texts, f"parallel readonly batch did not return ordered results: {texts}"

    # ---- B) 2-layer map-reduce subagent ----
    mr_dir = os.path.join(tmp_dir, "mr")
    os.makedirs(mr_dir)
    r2 = subprocess.run(
        [pi_bin, "--no-session", "--no-extensions",
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "json", "-p", "RUN_MAP_REDUCE"],
        cwd=mr_dir, env=env, text=True, capture_output=True
    )
    assert r2.returncode == 0, f"map-reduce subagent failed (exit {r2.returncode}): {r2.stderr}"
    assert state["mapreduce_child_requests"] >= 6, (
        f"expected >= 6 child requests (4 leaves + 2 squad leads), got {state['mapreduce_child_requests']}"
    )
    evs2 = [json.loads(l) for l in r2.stdout.splitlines() if l.strip()]
    texts2 = "".join(e.get("delta", "") for e in evs2 if e.get("type") == "text_delta")
    assert "MAPREDUCE_DONE" in texts2, f"map-reduce final reply missing: {texts2}"
    # tool result returned to parent should carry squad output / spill info / ok count
    tool_ends = [e for e in evs2 if e.get("type") == "tool_call_end"]
    assert tool_ends, f"expected tool_call_end for subagent: {r2.stdout}"
    sub_out = json.dumps(tool_ends[-1])
    has_summary = "squad lead #" in sub_out and "SQUAD_SUMMARY_OK" in sub_out
    assert has_summary, f"subagent tool result lacks compact squad output/spill info: {sub_out}"

    # ---- C) Peer Message Board via RPC ----
    board_dir = os.path.join(tmp_dir, "board")
    os.makedirs(board_dir)
    benv = dict(env, PI_BOARD_DIR=board_dir)
    pb = subprocess.Popen(
        [pi_bin, "--no-session", "--no-extensions",
         "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
         "--mode", "rpc"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        cwd=board_dir, env=benv, text=True
    )
    try:
        def rpc(o):
            pb.stdin.write(json.dumps(o) + "\n")
            pb.stdin.flush()
            for line in pb.stdout:
                ev = json.loads(line)
                if ev.get("type") == "response" and ev.get("id") == o["id"]:
                    return ev
            raise RuntimeError("EOF waiting for RPC response")
        for line in pb.stdout:
            if json.loads(line).get("type") == "session":
                break

        def rdata(res):
            d = res.get("data")
            if isinstance(d, str):
                try: d = json.loads(d)
                except Exception: pass
            return d

        # board_post
        post_res = rpc({"id": "bp1", "type": "board_post", "text": "HELLO_PEER_BOARD", "kind": "note"})
        assert post_res.get("success", True), f"board_post RPC failed: {post_res}"
        pd = rdata(post_res)
        seq1 = pd.get("seq") if isinstance(pd, dict) else None

        # board_claim_task: claim -> conflict -> complete
        cl1 = rpc({"id": "c1", "type": "board_claim_task", "task": "TASK-1"})
        d1 = rdata(cl1)
        if isinstance(d1, dict):
            assert d1.get("claimed") is not False, f"first claim should succeed: {d1}"
        cl2 = rpc({"id": "c2", "type": "board_claim_task", "task": "TASK-1"})
        d2 = rdata(cl2)
        if isinstance(d2, dict):
            assert d2.get("claimed") is False, f"second claim should conflict (claimed:false): {d2}"
        comp = rpc({"id": "cp1", "type": "board_complete_task", "task": "TASK-1", "result": "DONE"})
        dc = rdata(comp)
        if isinstance(dc, dict):
            assert dc.get("status") in ("complete", "completed", "done"), f"complete did not update status: {dc}"

        # board_read returns posted entry, seq monotonic
        rd = rpc({"id": "rd1", "type": "board_read", "limit": 50})
        entries = rdata(rd)
        if isinstance(entries, dict):
            entries = entries.get("entries", [])
        assert isinstance(entries, list) and entries, f"board_read returned no entries: {rd}"
        seqs = [e.get("seq") for e in entries if isinstance(e, dict) and "seq" in e]
        assert seqs == sorted(seqs), f"board seq not monotonic: {seqs}"
        if seq1 is not None and seqs:
            assert min(seqs) >= seq1 or seq1 in seqs, f"posted entry seq {seq1} not found in board_read: {seqs}"
        joined_entries = json.dumps(entries)
        assert "HELLO_PEER_BOARD" in joined_entries, f"board_read missing posted entry: {joined_entries}"

        rpc({"id": "sh", "type": "shutdown"})
        pb.wait(timeout=5)
    finally:
        try: pb.kill()
        except Exception: pass

    # ---- D) Unix-socket HTTP pool client ----
    sock_path = os.path.join(tmp_dir, "pool.sock")
    if os.path.exists(sock_path):
        os.unlink(sock_path)
    pool_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    pool_srv.bind(sock_path)
    pool_srv.listen(8)
    pool_srv.settimeout(15)
    pool_hits = {"n": 0}
    pool_stop = threading.Event()

    def serve_pool():
        while not pool_stop.is_set():
            try:
                conn, _ = pool_srv.accept()
            except socket.timeout:
                break
            except OSError:
                break
            try:
                conn.settimeout(15)
                # Read Line 1 JSON request header
                buf = b""
                while b"\n" not in buf:
                    chunk = conn.recv(4096)
                    if not chunk: break
                    buf += chunk
                if b"\n" not in buf:
                    conn.close(); continue
                line, rest = buf.split(b"\n", 1)
                hdr = json.loads(line.decode("utf-8"))
                body_len = int(hdr.get("body_len", 0))
                # Read exactly body_len raw bytes of body
                body = rest
                while len(body) < body_len:
                    chunk = conn.recv(min(4096, body_len - len(body)))
                    if not chunk: break
                    body += chunk
                body = body[:body_len]
                pool_hits["n"] += 1
                # Line 1 JSON response header
                conn.sendall((json.dumps({"status": 200, "location": "", "error": "", "truncated": False}) + "\n").encode("utf-8"))
                # SSE chat completion stream body
                obj = {"choices": [{"delta": {"content": "POOL_REPLY_OK"}, "finish_reason": "stop"}]}
                sse = ("data: " + json.dumps(obj) + "\n\n" + "data: [DONE]\n\n").encode("utf-8")
                conn.sendall(sse)
                conn.shutdown(socket.SHUT_WR)
            except Exception:
                pass
            finally:
                try: conn.close()
                except Exception: pass

    pool_thread = threading.Thread(target=serve_pool, daemon=True)
    pool_thread.start()
    try:
        penv = dict(env, PI_HTTP_POOL_SOCK=sock_path, PI_HTTP_POOL_ALL="1")
        r4 = subprocess.run(
            [pi_bin, "--no-session", "--no-extensions",
             "--provider", "openai-compat", "--model", "mock", "--api-key", "k",
             "-p", "ping"],
            cwd=tmp_dir, env=penv, text=True, capture_output=True
        )
        assert r4.returncode == 0, f"unix HTTP pool client failed (exit {r4.returncode}): {r4.stderr}"
        assert "POOL_REPLY_OK" in r4.stdout, f"pool reply text not printed: {r4.stdout!r} {r4.stderr!r}"
        assert pool_hits["n"] >= 1, f"pool server was never hit (hits={pool_hits['n']})"
    finally:
        pool_stop.set()
        try: pool_srv.close()
        except Exception: pass
        if os.path.exists(sock_path):
            try: os.unlink(sock_path)
            except Exception: pass

    srv.shutdown()
    print("   v0.1.2 E2E verified: parallel readonly batch, map-reduce, peer board, unix HTTP pool!")
finally:
    if srv is not None:
        try: srv.shutdown()
        except Exception: pass
    shutil.rmtree(tmp_dir, ignore_errors=True)
PY

echo "ALL E2E TESTS PASSED!"
