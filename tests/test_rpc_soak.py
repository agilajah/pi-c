#!/usr/bin/env python3
"""Warm RPC daemon soak test for pi-c (checks flat RSS and clean shutdown/LSan)."""
import http.server
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading


def read_rss_kb(pid: int) -> int:
    try:
        with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        return -1
    return -1


def main() -> int:
    if len(sys.argv) < 2:
        print("Usage: test_rpc_soak.py <pi-binary> [turns]", file=sys.stderr)
        return 2
    pi_bin = os.path.abspath(sys.argv[1])
    turns = int(sys.argv[2]) if len(sys.argv) >= 3 else 300
    is_san = "san" in os.path.basename(pi_bin)
    max_growth_kb = (16 * 1024) if is_san else (8 * 1024)

    tmp_dir = tempfile.mkdtemp(prefix="pi_soak_")
    alt_dir = os.path.join(tmp_dir, "alt")
    os.makedirs(alt_dir, exist_ok=True)
    with open(os.path.join(tmp_dir, "a.txt"), "w", encoding="utf-8") as f:
        f.write("SOAK_A\n")
    with open(os.path.join(alt_dir, "a.txt"), "w", encoding="utf-8") as f:
        f.write("SOAK_B\n")

    class SoakMock(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get("Content-Length", "0"))
            req = json.loads(self.rfile.read(n).decode("utf-8"))
            msgs = req.get("messages", [])
            last_user = ""
            for m in reversed(msgs):
                if m.get("role") == "user":
                    last_user = str(m.get("content", ""))
                    break
            has_tool_after_user = False
            for m in reversed(msgs):
                if m.get("role") == "user":
                    break
                if m.get("role") == "tool":
                    has_tool_after_user = True
                    break

            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()

            if "USE_READ" in last_user and not has_tool_after_user:
                obj = {
                    "choices": [{
                        "delta": {
                            "tool_calls": [{
                                "index": 0,
                                "id": "tc_1",
                                "function": {"name": "read", "arguments": '{"path":"a.txt"}'}
                            }]
                        },
                        "finish_reason": "tool_calls"
                    }]
                }
            else:
                obj = {
                    "choices": [{
                        "delta": {"content": "SOAK_OK"},
                        "finish_reason": "stop"
                    }],
                    "usage": {"prompt_tokens": 12, "completion_tokens": 4, "prompt_tokens_details": {"cached_tokens": 8}}
                }
            self.wfile.write(("data: " + json.dumps(obj) + "\n\n").encode("utf-8"))
            self.wfile.write(b"data: [DONE]\n\n")
            self.wfile.flush()

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), SoakMock)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()

    env = dict(os.environ, PI_BASE_URL=f"http://127.0.0.1:{port}/v1")
    proc = subprocess.Popen(
        [
            pi_bin,
            "--no-session",
            "--no-extensions",
            "--provider", "openai-compat",
            "--model", "mock",
            "--api-key", "k",
            "--mode", "rpc",
        ],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        cwd=tmp_dir,
        env=env,
        text=True,
    )

    def send(obj):
        proc.stdin.write(json.dumps(obj) + "\n")
        proc.stdin.flush()

    def recv_until(pred):
        for line in proc.stdout:
            ev = json.loads(line)
            if pred(ev):
                return ev
        stderr = proc.stderr.read()
        raise RuntimeError(f"EOF waiting for RPC event; stderr:\n{stderr}")

    rss_start = -1
    rss_end = -1
    try:
        recv_until(lambda e: e.get("type") == "session")
        for i in range(1, turns + 1):
            req_id = f"p{i}"
            msg = f"USE_READ {i}" if (i % 2 == 0) else f"HELLO {i}"
            send({"id": req_id, "type": "prompt", "message": msg})
            ev = recv_until(lambda e: e.get("type") == "agent_end" and e.get("request_id") == req_id)
            if not ev.get("ok"):
                raise RuntimeError(f"turn {i} failed: {ev}")

            if i % 10 == 0:
                send({"id": f"st{i}", "type": "get_state"})
                assert recv_until(lambda e: e.get("id") == f"st{i}").get("success")
                send({"id": f"ms{i}", "type": "get_messages"})
                assert recv_until(lambda e: e.get("id") == f"ms{i}").get("success")
                send({"id": f"lt{i}", "type": "list_tools"})
                assert recv_until(lambda e: e.get("id") == f"lt{i}").get("success")

            if i % 50 == 0:
                send({"id": f"ns{i}", "type": "new_session"})
                assert recv_until(lambda e: e.get("id") == f"ns{i}").get("success")
                target = alt_dir if (i // 50) % 2 == 1 else tmp_dir
                send({"id": f"cd{i}", "type": "set_cwd", "cwd": target})
                assert recv_until(lambda e: e.get("id") == f"cd{i}").get("success")
                if i == 50:
                    rss_start = read_rss_kb(proc.pid)

        rss_end = read_rss_kb(proc.pid)
        send({"id": "sh", "type": "shutdown"})
        assert recv_until(lambda e: e.get("id") == "sh").get("success")
        rc = proc.wait(timeout=30)
        stderr = proc.stderr.read()
        if rc != 0:
            raise RuntimeError(f"daemon exited with code {rc}; stderr:\n{stderr}")

        if rss_start > 0 and rss_end > 0:
            delta_kb = rss_end - rss_start
            print(f"RPC soak ({turns} turns): RSS {rss_start} KB -> {rss_end} KB (delta {delta_kb:+} KB, limit +{max_growth_kb} KB)")
            if delta_kb > max_growth_kb:
                raise RuntimeError(f"RSS grew too much: +{delta_kb} KB > +{max_growth_kb} KB")
        else:
            print(f"RPC soak ({turns} turns): clean exit rc=0 (RSS unavailable on this OS)")
        return 0
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
        srv.shutdown()
        shutil.rmtree(tmp_dir, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
